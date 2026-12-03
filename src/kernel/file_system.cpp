// Virtual file system and the Nt* file imports.
//   game:\ d:\ \Device\Cdrom0\        -> the dump folder (read only, writes go to an overlay)
//   cache:\ e:\ hdd:\ devkit:\ ...    -> <data folder>/<device>
#include "kernel.h"
#include "../core/platform.h"

#include <filesystem>
#include <algorithm>
#include <cstdio>

namespace fs = std::filesystem;

namespace wolf
{
    static std::string s_gameDir, s_dataDir;
    static std::mutex s_fsLock;
    static std::unordered_map<std::string, std::string> s_symlinks; // lowercase link ("save:") -> target guest path
    static std::unordered_map<std::string, std::string> s_hostMounts; // lowercase link -> host directory (content packages)

    const std::string& FileSystemDataDir() { return s_dataDir; }

    static std::string Lower(std::string s)
    {
        for (auto& c : s) c = char(tolower(uint8_t(c)));
        return s;
    }

    void FileSystemInit(const std::string& gameDir, const std::string& dataDir)
    {
        s_gameDir = gameDir;
        s_dataDir = dataDir;
        std::error_code ec;
        fs::create_directories(fs::u8path(dataDir), ec);
        LOGI("File system: game = %s, data = %s", gameDir.c_str(), dataDir.c_str());
    }

    void FileSystemAddSymlink(const std::string& link, const std::string& target)
    {
        std::lock_guard lock(s_fsLock);
        std::string l = Lower(link);
        while (!l.empty() && (l.back() == '\\' || l.back() == '/')) l.pop_back();
        if (l.rfind("\\??\\", 0) == 0) l = l.substr(4);
        if (target.rfind("HOST:", 0) == 0)
        {
            s_hostMounts[l] = target.substr(5);
            LOGI("Mount %s -> %s", l.c_str(), target.c_str() + 5);
            return;
        }
        s_symlinks[l] = target;
        LOGI("Symlink %s -> %s", l.c_str(), target.c_str());
    }

    void FileSystemRemoveSymlink(const std::string& link)
    {
        std::lock_guard lock(s_fsLock);
        std::string l = Lower(link);
        if (l.rfind("\\??\\", 0) == 0) l = l.substr(4);
        s_symlinks.erase(l);
        s_hostMounts.erase(l);
    }

    // Case-insensitive lookup of a relative path below root. Returns the best host path
    // (existing components resolved, the rest appended as given).
    static fs::path ResolveCaseInsensitive(const fs::path& root, const std::vector<std::string>& parts)
    {
        fs::path p = root;
        bool exists = true;
        for (const auto& part : parts)
        {
            if (part.empty() || part == ".") continue;
            if (part == "..") { p = p.parent_path(); continue; }
            fs::path candidate = p / fs::u8path(part);
            std::error_code ec;
            if (exists && !fs::exists(candidate, ec))
            {
                bool matched = false;
                if (fs::is_directory(p, ec))
                {
                    std::string lp = Lower(part);
                    for (auto& entry : fs::directory_iterator(p, ec))
                    {
                        if (Lower(ToUtf8(entry.path().filename())) == lp)
                        {
                            candidate = entry.path();
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched) exists = false;
            }
            p = candidate;
        }
        return p;
    }

    static std::vector<std::string> SplitPath(const std::string& s)
    {
        std::vector<std::string> parts;
        std::string cur;
        for (char c : s)
        {
            if (c == '\\' || c == '/') { if (!cur.empty()) parts.push_back(cur); cur.clear(); }
            else cur.push_back(c);
        }
        if (!cur.empty()) parts.push_back(cur);
        return parts;
    }

    std::string FileSystemResolve(const std::string& guestPathIn, bool& isWritable)
    {
        std::string path = guestPathIn;
        if (path.rfind("\\??\\", 0) == 0) path = path.substr(4);

        // resolve symbolic links (repeatedly, they can chain)
        for (int depth = 0; depth < 8; depth++)
        {
            std::lock_guard lock(s_fsLock);
            std::string lower = Lower(path);
            bool changed = false;
            for (auto& [link, target] : s_symlinks)
            {
                if (lower.rfind(link, 0) == 0 && (lower.size() == link.size() || lower[link.size()] == '\\' || lower[link.size()] == '/'))
                {
                    std::string rest = path.substr(link.size());
                    path = target + rest;
                    changed = true;
                    break;
                }
            }
            if (!changed) break;
        }

        std::string lower = Lower(path);
        {
            std::lock_guard lock(s_fsLock);
            for (auto& [link, hostDir] : s_hostMounts)
            {
                if (lower.rfind(link, 0) == 0 && (lower.size() == link.size() || lower[link.size()] == '\\' || lower[link.size()] == '/'))
                {
                    isWritable = true;
                    return ToUtf8(ResolveCaseInsensitive(fs::u8path(hostDir), SplitPath(path.substr(link.size()))));
                }
            }
        }
        std::string device, rest;
        struct Mount { const char* prefix; const char* hostSub; bool game; };
        static const Mount mounts[] = {
            { "\\device\\cdrom0", nullptr, true },
            { "\\device\\harddisk0\\partition1", "hdd", false },
            { "\\device\\harddisk0\\partition0", "hdd", false },
            { "\\device\\harddisk0\\cache0", "cache", false },
            { "\\device\\harddisk0\\cache1", "cache", false },
            { "\\device\\harddisk0\\systempartition", "system", false },
            { "\\device\\mu0", "mu0", false },
            { "\\device\\mass0", "usb", false },
            { "\\systemroot", "system", false },
        };
        fs::path root;
        bool game = false;
        bool matched = false;
        for (const auto& m : mounts)
        {
            size_t n = strlen(m.prefix);
            if (lower.rfind(m.prefix, 0) == 0 && (lower.size() == n || lower[n] == '\\'))
            {
                rest = path.substr(n);
                game = m.game;
                root = game ? fs::u8path(s_gameDir) : fs::u8path(s_dataDir) / m.hostSub;
                matched = true;
                break;
            }
        }
        if (!matched)
        {
            size_t colon = path.find(':');
            if (colon != std::string::npos)
            {
                device = Lower(path.substr(0, colon));
                rest = path.substr(colon + 1);
            }
            else
            {
                device = "game";
                rest = path;
            }
            if (device == "game" || device == "d" || device == "dvd" || device == "media")
            {
                game = true;
                root = fs::u8path(s_gameDir);
            }
            else if (device == "e" || device == "hdd" || device == "devkit" || device == "f")
                root = fs::u8path(s_dataDir) / "hdd";
            else if (device == "cache" || device == "z")
                root = fs::u8path(s_dataDir) / "cache";
            else
                root = fs::u8path(s_dataDir) / device;
        }

        auto parts = SplitPath(rest);
        if (game)
        {
            // writes to the game folder go to an overlay so the dump is never modified
            fs::path overlay = ResolveCaseInsensitive(fs::u8path(s_dataDir) / "game_overlay", parts);
            std::error_code ec;
            isWritable = true;
            if (fs::exists(overlay, ec)) return ToUtf8(overlay);
            fs::path original = ResolveCaseInsensitive(root, parts);
            if (fs::exists(original, ec)) { isWritable = false; return ToUtf8(original); }
            return ToUtf8(overlay);
        }
        std::error_code ec;
        fs::create_directories(root, ec);
        isWritable = true;
        return ToUtf8(ResolveCaseInsensitive(root, parts));
    }

    // ---------------------------------------------------------------- file objects

    struct KFile : KObject
    {
        KFile() : KObject(ObjectType::File) {}
        ~KFile() override { if (fp) fclose(fp); }
        std::string guestPath;
        std::string hostPath;
        bool directory = false;
        bool writable = false;
        FILE* fp = nullptr;
        uint64_t position = 0;
        std::mutex lock;
        std::vector<fs::directory_entry> entries;
        size_t enumIndex = 0;
        bool enumerated = false;
        bool consoleLog = false;   // qconsole.log: mirrored into our log
    };

    // fopen with UTF-8 paths on every platform
    static FILE* OpenHostFile(const std::string& path, const char* mode)
    {
#ifdef _WIN32
        wchar_t wmode[8] = {};
        for (int i = 0; mode[i] && i < 7; i++) wmode[i] = wchar_t(mode[i]);
        return _wfopen(fs::u8path(path).c_str(), wmode);
#else
        return fopen(path.c_str(), mode);
#endif
    }

    static uint64_t FileTimeOf(const fs::path& p)
    {
        std::error_code ec;
        auto t = fs::last_write_time(p, ec);
        if (ec) return PlatformSystemTimeFiletime();
        auto sys = std::chrono::time_point_cast<std::chrono::nanoseconds>(t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        uint64_t unix100 = uint64_t(sys.time_since_epoch().count() / 100);
        return unix100 + 116444736000000000ull;
    }

    static uint64_t FileSizeOf(KFile* f)
    {
        if (f->directory) return 0;
        std::error_code ec;
        auto s = fs::file_size(fs::u8path(f->hostPath), ec);
        return ec ? 0 : uint64_t(s);
    }

    static int Seek64(FILE* fp, uint64_t pos)
    {
#ifdef _WIN32
        return _fseeki64(fp, int64_t(pos), SEEK_SET);
#else
        return fseeko(fp, off_t(pos), SEEK_SET);
#endif
    }

    static std::string ObjectAttributesPath(uint32_t objAttr, uint32_t& rootHandle)
    {
        // X_OBJECT_ATTRIBUTES { be32 root_directory; be32 name (X_ANSI_STRING*); be32 attributes; }
        rootHandle = Load32(objAttr);
        return LoadAnsiString(Load32(objAttr + 4));
    }

    static uint32_t OpenFile(uint32_t handleOut, uint32_t objAttr, uint32_t ioStatus, uint32_t disposition,
                             uint32_t options, uint32_t desiredAccess)
    {
        uint32_t rootHandle = 0;
        std::string name = ObjectAttributesPath(objAttr, rootHandle);
        if (rootHandle && rootHandle != 0xFFFFFFFD)
        {
            auto* root = HandleLookupAs<KFile>(rootHandle, ObjectType::File);
            if (root) name = root->guestPath + (name.empty() || name[0] == '\\' ? "" : "\\") + name;
        }

        bool writable = false;
        std::string host = FileSystemResolve(name, writable);
        fs::path hp = fs::u8path(host);
        std::error_code ec;
        bool exists = fs::exists(hp, ec);
        bool isDir = exists && fs::is_directory(hp, ec);
        bool wantDir = options & 0x1;          // FILE_DIRECTORY_FILE
        bool wantNonDir = options & 0x40;      // FILE_NON_DIRECTORY_FILE
        bool wantWrite = desiredAccess & (0x2 | 0x4 | 0x40000000 | 0x10000000); // FILE_WRITE_DATA|APPEND|GENERIC_WRITE|GENERIC_ALL

        uint32_t info = 1; // FILE_OPENED
        // dispositions: 0 SUPERSEDE 1 OPEN 2 CREATE 3 OPEN_IF 4 OVERWRITE 5 OVERWRITE_IF
        if (!exists)
        {
            if (disposition == 1 || disposition == 4)
            {
                LOGT("NtCreateFile: %s not found (%s)", name.c_str(), host.c_str());
                if (ioStatus) { Store32(ioStatus, STATUS_OBJECT_NAME_NOT_FOUND); Store32(ioStatus + 4, 0); }
                std::error_code e2;
                return fs::exists(hp.parent_path(), e2) ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
            }
            if (!writable) return STATUS_ACCESS_DENIED;
            fs::create_directories(hp.parent_path(), ec);
            if (wantDir)
            {
                fs::create_directories(hp, ec);
                isDir = true;
            }
            else
            {
                FILE* tmp = OpenHostFile(host, "wb");
                if (!tmp) return STATUS_ACCESS_DENIED;
                fclose(tmp);
            }
            info = 2; // FILE_CREATED
        }
        else
        {
            if (disposition == 2)
            {
                if (ioStatus) { Store32(ioStatus, STATUS_OBJECT_NAME_COLLISION); Store32(ioStatus + 4, 0); }
                return STATUS_OBJECT_NAME_COLLISION;
            }
            if (wantDir && !isDir) return STATUS_NOT_A_DIRECTORY;
            if (wantNonDir && isDir) return STATUS_FILE_IS_A_DIRECTORY;
            if (!isDir && (disposition == 0 || disposition == 4 || disposition == 5))
            {
                if (!writable) return STATUS_ACCESS_DENIED;
                FILE* tmp = OpenHostFile(host, "wb");
                if (tmp) fclose(tmp);
                info = disposition == 0 ? 0 : 3; // SUPERSEDED / OVERWRITTEN
            }
        }

        auto* f = new KFile();
        f->guestPath = name;
        f->hostPath = host;
        {
            std::string lower = name;
            for (auto& c : lower) c = char(tolower((unsigned char)c));
            f->consoleLog = lower.size() >= 12 && lower.compare(lower.size() - 12, 12, "qconsole.log") == 0;
        }
        f->directory = isDir;
        f->writable = writable;
        if (!isDir)
        {
            if (wantWrite && writable) f->fp = OpenHostFile(host, "r+b");
            if (!f->fp) f->fp = OpenHostFile(host, "rb");
            if (!f->fp)
            {
                delete f;
                return STATUS_ACCESS_DENIED;
            }
        }
        uint32_t h = HandleCreate(f);
        Store32(handleOut, h);
        if (ioStatus) { Store32(ioStatus, STATUS_SUCCESS); Store32(ioStatus + 4, info); }
        LOGT("Opened %s -> %s (handle %X)", name.c_str(), host.c_str(), h);
        return STATUS_SUCCESS;
    }

    static void FinishIo(uint32_t ioStatus, uint32_t status, uint32_t information, uint32_t event)
    {
        if (ioStatus) { Store32(ioStatus, status); Store32(ioStatus + 4, information); }
        if (event) SetEventByHandle(event);
    }

    static void QueueApc(uint32_t routine, uint32_t context, uint32_t ioStatus)
    {
        if (!routine || !t_currentThread) return;
        std::lock_guard lock(g_dispatcherLock);
        t_currentThread->pendingApcs.push_back({ routine, { context, ioStatus, 0 } });
    }

    static void WriteNetworkOpenInfo(uint32_t out, const fs::path& p, bool dir, uint64_t size)
    {
        uint64_t t = FileTimeOf(p);
        Store64(out + 0x00, t);
        Store64(out + 0x08, t);
        Store64(out + 0x10, t);
        Store64(out + 0x18, t);
        Store64(out + 0x20, (size + 0xFFF) & ~uint64_t(0xFFF));
        Store64(out + 0x28, size);
        Store32(out + 0x30, dir ? 0x10 : 0x80);   // FILE_ATTRIBUTE_DIRECTORY / NORMAL
        Store32(out + 0x34, 0);
    }

    static bool WildcardMatch(const char* pattern, const char* s)
    {
        if (*pattern == 0) return *s == 0;
        if (*pattern == '*') return WildcardMatch(pattern + 1, s) || (*s && WildcardMatch(pattern, s + 1));
        if (*s && (*pattern == '?' || tolower(uint8_t(*pattern)) == tolower(uint8_t(*s)))) return WildcardMatch(pattern + 1, s + 1);
        return false;
    }
}

using namespace wolf;

WOLF_IMPORT(NtCreateFile)
{
    // (handle_out, desired_access, object_attributes, io_status, allocation_size, file_attributes, share_access, disposition, create_options)
    uint32_t status = OpenFile(ARG_U32(3), ARG_U32(5), ARG_U32(6), ARG_U32(10), ctx.r1.u32 ? Load32(ctx.r1.u32 + 0x54) : 0, ARG_U32(4));
    // create_options is the 9th argument -> stack
    RET(status);
}

WOLF_IMPORT(NtOpenFile)
{
    // (handle_out, desired_access, object_attributes, io_status, share_access, open_options)
    RET(OpenFile(ARG_U32(3), ARG_U32(5), ARG_U32(6), 1, ARG_U32(8), ARG_U32(4)));
}

WOLF_IMPORT(NtReadFile)
{
    // (handle, event, apc_routine, apc_context, io_status, buffer, length, byte_offset)
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f || !f->fp) RET(STATUS_INVALID_HANDLE);
    uint32_t buffer = ARG_U32(8), length = ARG_U32(9), offsetPtr = ARG_U32(10);
    size_t got = 0;
    {
        std::lock_guard lock(f->lock);
        if (offsetPtr)
        {
            int64_t off = int64_t(Load64(offsetPtr));
            if (off >= 0) f->position = uint64_t(off);
        }
        Seek64(f->fp, f->position);
        got = fread(Host(buffer), 1, length, f->fp);
        f->position += got;
    }
    uint32_t status = (got == 0 && length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    FinishIo(ARG_U32(7), status, uint32_t(got), ARG_U32(4));
    QueueApc(ARG_U32(5), ARG_U32(6), ARG_U32(7));
    RET(status);
}

WOLF_IMPORT(NtReadFileScatter)
{
    // (handle, event, apc_routine, apc_context, io_status, segment_array, length, byte_offset)
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f || !f->fp) RET(STATUS_INVALID_HANDLE);
    uint32_t segments = ARG_U32(8), length = ARG_U32(9), offsetPtr = ARG_U32(10);
    size_t total = 0;
    {
        std::lock_guard lock(f->lock);
        if (offsetPtr)
        {
            int64_t off = int64_t(Load64(offsetPtr));
            if (off >= 0) f->position = uint64_t(off);
        }
        Seek64(f->fp, f->position);
        uint32_t remaining = length;
        for (uint32_t i = 0; remaining > 0; i++)
        {
            uint32_t page = Load32(segments + i * 8 + 4);
            uint32_t chunk = std::min<uint32_t>(remaining, 0x1000);
            size_t got = fread(Host(page), 1, chunk, f->fp);
            total += got;
            remaining -= chunk;
            if (got < chunk) break;
        }
        f->position += total;
    }
    uint32_t status = (total == 0 && length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    FinishIo(ARG_U32(7), status, uint32_t(total), ARG_U32(4));
    QueueApc(ARG_U32(5), ARG_U32(6), ARG_U32(7));
    RET(status);
}

WOLF_IMPORT(NtWriteFile)
{
    // (handle, event, apc_routine, apc_context, io_status, buffer, length, byte_offset)
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f || !f->fp) RET(STATUS_INVALID_HANDLE);
    if (!f->writable) { FinishIo(ARG_U32(7), STATUS_ACCESS_DENIED, 0, ARG_U32(4)); RET(STATUS_ACCESS_DENIED); }
    uint32_t buffer = ARG_U32(8), length = ARG_U32(9), offsetPtr = ARG_U32(10);
    size_t put = 0;
    {
        std::lock_guard lock(f->lock);
        if (offsetPtr)
        {
            int64_t off = int64_t(Load64(offsetPtr));
            if (off >= 0) f->position = uint64_t(off);
        }
        Seek64(f->fp, f->position);
        put = fwrite(Host(buffer), 1, length, f->fp);
        fflush(f->fp);
        f->position += put;
    }
    if (f->consoleLog) LogGameConsole(reinterpret_cast<const char*>(Host(buffer)), length);
    FinishIo(ARG_U32(7), STATUS_SUCCESS, uint32_t(put), ARG_U32(4));
    QueueApc(ARG_U32(5), ARG_U32(6), ARG_U32(7));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtWriteFileGather)
{
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f || !f->fp || !f->writable) RET(STATUS_INVALID_HANDLE);
    uint32_t segments = ARG_U32(8), length = ARG_U32(9), offsetPtr = ARG_U32(10);
    size_t total = 0;
    {
        std::lock_guard lock(f->lock);
        if (offsetPtr)
        {
            int64_t off = int64_t(Load64(offsetPtr));
            if (off >= 0) f->position = uint64_t(off);
        }
        Seek64(f->fp, f->position);
        uint32_t remaining = length;
        for (uint32_t i = 0; remaining > 0; i++)
        {
            uint32_t page = Load32(segments + i * 8 + 4);
            uint32_t chunk = std::min<uint32_t>(remaining, 0x1000);
            total += fwrite(Host(page), 1, chunk, f->fp);
            remaining -= chunk;
        }
        fflush(f->fp);
        f->position += total;
    }
    FinishIo(ARG_U32(7), STATUS_SUCCESS, uint32_t(total), ARG_U32(4));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtFlushBuffersFile)
{
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (f && f->fp) fflush(f->fp);
    if (ARG_U32(4)) { Store32(ARG_U32(4), 0); Store32(ARG_U32(4) + 4, 0); }
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtQueryInformationFile)
{
    // (handle, io_status, info, length, class)
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f) RET(STATUS_INVALID_HANDLE);
    uint32_t out = ARG_U32(5), length = ARG_U32(6), cls = ARG_U32(7);
    uint64_t size = FileSizeOf(f);
    uint32_t written = 0;
    memset(Host(out), 0, length);
    switch (cls)
    {
    case 4: // FileBasicInformation
    {
        uint64_t t = FileTimeOf(fs::u8path(f->hostPath));
        for (int i = 0; i < 4; i++) Store64(out + i * 8, t);
        Store32(out + 0x20, f->directory ? 0x10 : 0x80);
        written = 0x28;
        break;
    }
    case 5: // FileStandardInformation
        Store64(out, (size + 0xFFF) & ~uint64_t(0xFFF));
        Store64(out + 8, size);
        Store32(out + 16, 1);
        Store8(out + 20, 0);
        Store8(out + 21, f->directory);
        written = 0x18;
        break;
    case 14: // FilePositionInformation
        Store64(out, f->position);
        written = 8;
        break;
    case 20: // FileEndOfFileInformation
        Store64(out, size);
        written = 8;
        break;
    case 34: // FileNetworkOpenInformation
        WriteNetworkOpenInfo(out, fs::u8path(f->hostPath), f->directory, size);
        written = 0x38;
        break;
    case 35: // FileXctdCompressionInformation
        Store32(out, 0);
        written = 4;
        break;
    default:
        LOGW("NtQueryInformationFile: class %u not implemented", cls);
        RET(STATUS_INVALID_PARAMETER);
    }
    if (ARG_U32(4)) { Store32(ARG_U32(4), STATUS_SUCCESS); Store32(ARG_U32(4) + 4, written); }
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtSetInformationFile)
{
    // (handle, io_status, info, length, class)
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f) RET(STATUS_INVALID_HANDLE);
    uint32_t in = ARG_U32(5), cls = ARG_U32(7);
    switch (cls)
    {
    case 14: // FilePositionInformation
        f->position = Load64(in);
        break;
    case 19: // FileAllocationInformation
    case 20: // FileEndOfFileInformation
        if (f->writable && f->fp)
        {
            std::error_code ec;
            fflush(f->fp);
            fs::resize_file(fs::u8path(f->hostPath), Load64(in), ec);
        }
        break;
    case 4: case 13: // basic / disposition
        break;
    default:
        LOGW("NtSetInformationFile: class %u ignored", cls);
        break;
    }
    if (ARG_U32(4)) { Store32(ARG_U32(4), STATUS_SUCCESS); Store32(ARG_U32(4) + 4, 0); }
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtQueryFullAttributesFile)
{
    // (object_attributes, FILE_NETWORK_OPEN_INFORMATION*)
    uint32_t root = 0;
    std::string name = ObjectAttributesPath(ARG_U32(3), root);
    if (root && root != 0xFFFFFFFD)
    {
        auto* r = HandleLookupAs<KFile>(root, ObjectType::File);
        if (r) name = r->guestPath + "\\" + name;
    }
    bool writable;
    std::string host = FileSystemResolve(name, writable);
    std::error_code ec;
    fs::path p = fs::u8path(host);
    if (!fs::exists(p, ec))
    {
        LOGT("NtQueryFullAttributesFile: %s not found", name.c_str());
        RET(STATUS_OBJECT_NAME_NOT_FOUND);
    }
    bool dir = fs::is_directory(p, ec);
    WriteNetworkOpenInfo(ARG_U32(4), p, dir, dir ? 0 : uint64_t(fs::file_size(p, ec)));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtQueryDirectoryFile)
{
    // (handle, event, apc_routine, apc_context, io_status, info, length, file_name (ANSI_STRING*), restart_scan)
    auto* f = HandleLookupAs<KFile>(ARG_U32(3), ObjectType::File);
    if (!f || !f->directory) RET(STATUS_INVALID_HANDLE);
    uint32_t out = ARG_U32(8), length = ARG_U32(9);
    std::string pattern = ARG_U32(10) ? LoadAnsiString(ARG_U32(10)) : "*";
    if (pattern.empty()) pattern = "*";
    bool restart = Load32(ctx.r1.u32 + 0x54) != 0;

    std::lock_guard lock(f->lock);
    if (!f->enumerated || restart)
    {
        f->entries.clear();
        std::error_code ec;
        for (auto& e : fs::directory_iterator(fs::u8path(f->hostPath), ec))
            if (WildcardMatch(pattern.c_str(), ToUtf8(e.path().filename()).c_str()))
                f->entries.push_back(e);
        f->enumIndex = 0;
        bool first = !f->enumerated || restart;
        f->enumerated = true;
        if (f->entries.empty() && first)
        {
            FinishIo(ARG_U32(7), STATUS_NO_SUCH_FILE, 0, ARG_U32(4));
            RET(STATUS_NO_SUCH_FILE);
        }
    }
    if (f->enumIndex >= f->entries.size())
    {
        FinishIo(ARG_U32(7), STATUS_NO_MORE_FILES, 0, ARG_U32(4));
        RET(STATUS_NO_MORE_FILES);
    }
    const auto& e = f->entries[f->enumIndex++];
    std::string fname = ToUtf8(e.path().filename());
    uint32_t needed = 0x40 + uint32_t(fname.size());
    if (needed > length) RET(STATUS_BUFFER_TOO_SMALL);
    memset(Host(out), 0, needed);
    std::error_code ec;
    bool dir = e.is_directory(ec);
    uint64_t size = dir ? 0 : uint64_t(e.file_size(ec));
    uint64_t t = FileTimeOf(e.path());
    Store32(out + 0x00, 0);              // NextEntryOffset
    Store32(out + 0x04, uint32_t(f->enumIndex));
    Store64(out + 0x08, t); Store64(out + 0x10, t); Store64(out + 0x18, t); Store64(out + 0x20, t);
    Store64(out + 0x28, size);
    Store64(out + 0x30, (size + 0xFFF) & ~uint64_t(0xFFF));
    Store32(out + 0x38, dir ? 0x10 : 0x80);
    Store32(out + 0x3C, uint32_t(fname.size()));
    memcpy(Host(out + 0x40), fname.data(), fname.size());
    FinishIo(ARG_U32(7), STATUS_SUCCESS, needed, ARG_U32(4));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtQueryVolumeInformationFile)
{
    // (handle, io_status, info, length, class)
    uint32_t out = ARG_U32(5), length = ARG_U32(6), cls = ARG_U32(7);
    memset(Host(out), 0, length);
    uint32_t written = 0;
    switch (cls)
    {
    case 1: // FileFsVolumeInformation
        Store64(out, PlatformSystemTimeFiletime());
        Store32(out + 8, 0x12345678);
        Store32(out + 12, 4);
        Store8(out + 16, 0);
        memcpy(Host(out + 18), "WOLF", 4);
        written = 22;
        break;
    case 3: // FileFsSizeInformation
        Store64(out, 0x400000);   // total allocation units
        Store64(out + 8, 0x200000);
        Store32(out + 16, 8);     // sectors per unit
        Store32(out + 20, 512);
        written = 24;
        break;
    case 5: // FileFsAttributeInformation
        Store32(out, 0x6);
        Store32(out + 4, 255);
        Store32(out + 8, 4);
        memcpy(Host(out + 12), "FATX", 4);
        written = 16;
        break;
    default:
        LOGW("NtQueryVolumeInformationFile: class %u", cls);
        RET(STATUS_INVALID_PARAMETER);
    }
    if (ARG_U32(4)) { Store32(ARG_U32(4), STATUS_SUCCESS); Store32(ARG_U32(4) + 4, written); }
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(NtDeviceIoControlFile)
{
    LOGT("NtDeviceIoControlFile handle %X code %X", ARG_U32(3), ARG_U32(8));
    RET(STATUS_NOT_SUPPORTED);
}

WOLF_IMPORT(ObCreateSymbolicLink)
{
    // (link ANSI_STRING*, target ANSI_STRING*)
    FileSystemAddSymlink(LoadAnsiString(ARG_U32(3)), LoadAnsiString(ARG_U32(4)));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(ObDeleteSymbolicLink)
{
    FileSystemRemoveSymlink(LoadAnsiString(ARG_U32(3)));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(IoDismountVolume) { RET(STATUS_SUCCESS); }
WOLF_IMPORT(IoDismountVolumeByFileHandle) { RET(STATUS_SUCCESS); }
