// xboxkrnl.exe: Rtl*, debugging, Xex*, Ex*, Io*, Hal*, crypto and printf style helpers.
#include "kernel.h"
#include "../core/platform.h"

#include <TinySHA1.hpp>
#include <cmath>

namespace wolf
{
    // Fetches the n-th integer argument of a variadic call (registers r3..r10, then the stack).
    static uint64_t VarArg(PPCContext& ctx, int index)
    {
        switch (index)
        {
        case 0: return ctx.r3.u64; case 1: return ctx.r4.u64; case 2: return ctx.r5.u64; case 3: return ctx.r6.u64;
        case 4: return ctx.r7.u64; case 5: return ctx.r8.u64; case 6: return ctx.r9.u64; case 7: return ctx.r10.u64;
        default: return Load64(ctx.r1.u32 + 0x50 + uint32_t(index - 8) * 8);
        }
    }

    std::string GuestFormat(const std::string& fmt, PPCContext& ctx, int firstArgReg, uint32_t vaList)
    {
        int argIndex = firstArgReg;
        uint32_t vaPos = vaList;
        auto next = [&]() -> uint64_t {
            if (vaList)
            {
                uint64_t v = Load64(vaPos);
                vaPos += 8;
                return v;
            }
            return VarArg(ctx, argIndex++);
        };

        std::string out;
        for (size_t i = 0; i < fmt.size(); i++)
        {
            char c = fmt[i];
            if (c != '%') { out.push_back(c); continue; }
            size_t start = i++;
            if (i < fmt.size() && fmt[i] == '%') { out.push_back('%'); continue; }
            std::string spec = "%";
            while (i < fmt.size() && strchr("-+ #0", fmt[i])) spec.push_back(fmt[i++]);
            if (i < fmt.size() && fmt[i] == '*') { spec += std::to_string(int32_t(next())); i++; }
            while (i < fmt.size() && isdigit(uint8_t(fmt[i]))) spec.push_back(fmt[i++]);
            if (i < fmt.size() && fmt[i] == '.')
            {
                spec.push_back(fmt[i++]);
                if (i < fmt.size() && fmt[i] == '*') { spec += std::to_string(int32_t(next())); i++; }
                while (i < fmt.size() && isdigit(uint8_t(fmt[i]))) spec.push_back(fmt[i++]);
            }
            bool isLong64 = false, isShort = false, isWide = false;
            while (i < fmt.size() && strchr("hlLqjztI", fmt[i]))
            {
                if (fmt[i] == 'l' && i + 1 < fmt.size() && fmt[i + 1] == 'l') { isLong64 = true; i += 2; continue; }
                if (fmt[i] == 'I' && fmt.compare(i, 3, "I64") == 0) { isLong64 = true; i += 3; continue; }
                if (fmt[i] == 'h') isShort = true;
                if (fmt[i] == 'l' || fmt[i] == 'w') isWide = true;
                if (fmt[i] == 'q' || fmt[i] == 'L') isLong64 = true;
                i++;
            }
            if (i >= fmt.size()) break;
            char conv = fmt[i];
            char buf[512];
            switch (conv)
            {
            case 'd': case 'i':
            {
                uint64_t v = next();
                if (isLong64) snprintf(buf, sizeof(buf), (spec + "lld").c_str(), (long long)v);
                else snprintf(buf, sizeof(buf), (spec + "d").c_str(), isShort ? int(int16_t(v)) : int(int32_t(v)));
                out += buf;
                break;
            }
            case 'u': case 'x': case 'X': case 'o':
            {
                uint64_t v = next();
                if (isLong64) snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), (unsigned long long)v);
                else snprintf(buf, sizeof(buf), (spec + conv).c_str(), unsigned(isShort ? uint16_t(v) : uint32_t(v)));
                out += buf;
                break;
            }
            case 'p':
                snprintf(buf, sizeof(buf), "%08X", uint32_t(next()));
                out += buf;
                break;
            case 'c':
                out.push_back(char(next()));
                break;
            case 's': case 'S':
            {
                uint32_t p = uint32_t(next());
                std::string s = (conv == 'S' || isWide) ? Narrow(LoadWString(p)) : (p ? LoadString(p) : "(null)");
                snprintf(buf, sizeof(buf), (spec + "s").c_str(), s.c_str());
                out += buf;
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            {
                uint64_t bits = next();
                double d;
                memcpy(&d, &bits, 8);
                snprintf(buf, sizeof(buf), (spec + conv).c_str(), d);
                out += buf;
                break;
            }
            case 'n':
                next();
                break;
            default:
                out.append(fmt, start, i - start + 1);
                break;
            }
        }
        return out;
    }

    static void TrimNewline(std::string& s)
    {
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    }
}

using namespace wolf;

// ------------------------------------------------------------------ debug output

WOLF_IMPORT(DbgPrint)
{
    std::string s = GuestFormat(LoadString(ARG_U32(3)), ctx, 1, 0);
    TrimNewline(s);
    LOGI("[DbgPrint] %s", s.c_str());
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(DbgBreakPoint)
{
    LOGW("DbgBreakPoint hit (continuing)");
    RET(0);
}

WOLF_IMPORT(KeBugCheck)
{
    LOGE("KeBugCheck(%08X)", ARG_U32(3));
    LogFlush();
    ThreadsRequestExit(0xDEAD);
    ThreadExitCurrent(0xDEAD);
}

WOLF_IMPORT(KeBugCheckEx)
{
    LOGE("KeBugCheckEx(%08X, %08X, %08X, %08X, %08X)", ARG_U32(3), ARG_U32(4), ARG_U32(5), ARG_U32(6), ARG_U32(7));
    LogFlush();
    ThreadsRequestExit(0xDEAD);
    ThreadExitCurrent(0xDEAD);
}

WOLF_IMPORT(sprintf)
{
    std::string s = GuestFormat(LoadString(ARG_U32(4)), ctx, 2, 0);
    memcpy(Host(ARG_U32(3)), s.c_str(), s.size() + 1);
    RET(s.size());
}

WOLF_IMPORT(_snprintf)
{
    std::string s = GuestFormat(LoadString(ARG_U32(5)), ctx, 3, 0);
    uint32_t count = ARG_U32(4);
    if (!count) RET(s.size());
    size_t n = std::min<size_t>(s.size(), count);
    memcpy(Host(ARG_U32(3)), s.data(), n);
    if (n < count) Store8(ARG_U32(3) + uint32_t(n), 0);
    RET(s.size() >= count ? uint32_t(-1) : uint32_t(s.size()));
}

WOLF_IMPORT(_vsnprintf)
{
    std::string s = GuestFormat(LoadString(ARG_U32(5)), ctx, 0, ARG_U32(6));
    uint32_t count = ARG_U32(4);
    if (!count) RET(s.size());
    size_t n = std::min<size_t>(s.size(), count);
    memcpy(Host(ARG_U32(3)), s.data(), n);
    if (n < count) Store8(ARG_U32(3) + uint32_t(n), 0);
    RET(s.size() >= count ? uint32_t(-1) : uint32_t(s.size()));
}

// ------------------------------------------------------------------ exceptions

WOLF_IMPORT(RtlRaiseException)
{
    uint32_t rec = ARG_U32(3);
    uint32_t code = Load32(rec);
    if (code == 0x406D1388)
    {
        // MSVC SetThreadName: info[0]=type 0x1000, info[1]=name, info[2]=thread id
        uint32_t namePtr = Load32(rec + 0x18);
        uint32_t tid = Load32(rec + 0x1C);
        std::string name = LoadString(namePtr, 64);
        GuestThread* t = tid == 0xFFFFFFFF ? t_currentThread : ThreadFromId(tid);
        if (t)
        {
            t->name = name;
            if (t == t_currentThread) PlatformSetThreadName(name.c_str());
        }
        LOGI("Thread %u named \"%s\"", t ? t->threadId : tid, name.c_str());
        RET(0);
    }
    LOGW("RtlRaiseException code %08X flags %08X address %08X (ignored)", code, Load32(rec + 4), Load32(rec + 0xC));
    RET(0);
}

WOLF_IMPORT(RtlUnwind) { LOGW("RtlUnwind called (not supported)"); RET(0); }
WOLF_IMPORT(RtlCaptureContext) { memset(Host(ARG_U32(3)), 0, 0x200); RET(0); }
WOLF_IMPORT(__C_specific_handler) { RET(1); /* ExceptionContinueSearch */ }

// ------------------------------------------------------------------ strings & memory

WOLF_IMPORT(RtlInitAnsiString)
{
    uint32_t dst = ARG_U32(3), src = ARG_U32(4);
    uint16_t len = src ? uint16_t(LoadString(src, 0xFFFE).size()) : 0;
    Store16(dst, len);
    Store16(dst + 2, src ? uint16_t(len + 1) : 0);
    Store32(dst + 4, src);
    RET(0);
}

WOLF_IMPORT(RtlInitUnicodeString)
{
    uint32_t dst = ARG_U32(3), src = ARG_U32(4);
    uint16_t len = src ? uint16_t(LoadWString(src, 0x7FFE).size() * 2) : 0;
    Store16(dst, len);
    Store16(dst + 2, src ? uint16_t(len + 2) : 0);
    Store32(dst + 4, src);
    RET(0);
}

WOLF_IMPORT(RtlFreeAnsiString)
{
    uint32_t buf = Load32(ARG_U32(3) + 4);
    if (buf) g_virtualHeap.Free(buf);
    Store32(ARG_U32(3) + 4, 0);
    Store16(ARG_U32(3), 0);
    Store16(ARG_U32(3) + 2, 0);
    RET(0);
}

WOLF_IMPORT(RtlUnicodeStringToAnsiString)
{
    // (destination ANSI_STRING*, source UNICODE_STRING*, allocate)
    uint32_t dst = ARG_U32(3), src = ARG_U32(4);
    uint16_t lenBytes = Load16(src);
    uint32_t srcBuf = Load32(src + 4);
    std::string s;
    for (uint32_t i = 0; i < lenBytes / 2u; i++)
    {
        uint16_t c = Load16(srcBuf + i * 2);
        s.push_back(c < 0x80 ? char(c) : '?');
    }
    uint32_t buf;
    if (ARG_U32(5))
    {
        buf = g_virtualHeap.Alloc(uint32_t(s.size() + 1));
        Store16(dst + 2, uint16_t(s.size() + 1));
        Store32(dst + 4, buf);
    }
    else
    {
        buf = Load32(dst + 4);
        if (Load16(dst + 2) < s.size() + 1) RET(STATUS_BUFFER_TOO_SMALL);
    }
    memcpy(Host(buf), s.c_str(), s.size() + 1);
    Store16(dst, uint16_t(s.size()));
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(RtlMultiByteToUnicodeN)
{
    // (dst, dst_size_bytes, result_size_ptr, src, src_size)
    uint32_t n = std::min(ARG_U32(4) / 2, ARG_U32(7));
    for (uint32_t i = 0; i < n; i++) Store16(ARG_U32(3) + i * 2, Load8(ARG_U32(6) + i));
    if (ARG_U32(5)) Store32(ARG_U32(5), n * 2);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(RtlUnicodeToMultiByteN)
{
    // (dst, dst_size, result_size_ptr, src, src_size_bytes)
    uint32_t n = std::min(ARG_U32(4), ARG_U32(7) / 2);
    for (uint32_t i = 0; i < n; i++)
    {
        uint16_t c = Load16(ARG_U32(6) + i * 2);
        Store8(ARG_U32(3) + i, c < 0x100 ? uint8_t(c) : '?');
    }
    if (ARG_U32(5)) Store32(ARG_U32(5), n);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(RtlUpcaseUnicodeChar)
{
    uint32_t c = ARG_U32(3) & 0xFFFF;
    RET(c < 0x80 ? uint32_t(toupper(int(c))) : c);
}

WOLF_IMPORT(RtlCompareStringN)
{
    // (string1, length1, string2, length2, case_insensitive?) - lengths in chars
    uint32_t a = ARG_U32(3), la = ARG_U32(4), b = ARG_U32(5), lb = ARG_U32(6);
    bool ci = ARG_U32(7) != 0;
    uint32_t n = std::min(la, lb);
    for (uint32_t i = 0; i < n; i++)
    {
        int ca = Load8(a + i), cb = Load8(b + i);
        if (ci) { ca = toupper(ca); cb = toupper(cb); }
        if (ca != cb) RET(uint32_t(ca - cb));
    }
    RET(uint32_t(int32_t(la) - int32_t(lb)));
}

WOLF_IMPORT(RtlCompareMemoryUlong)
{
    // (source, length, pattern) -> number of matching bytes
    uint32_t src = ARG_U32(3), len = ARG_U32(4) & ~3u, pattern = ARG_U32(5);
    uint32_t i = 0;
    for (; i < len; i += 4)
        if (Load32(src + i) != pattern) break;
    RET(i);
}

WOLF_IMPORT(RtlFillMemoryUlong)
{
    uint32_t dst = ARG_U32(3), len = ARG_U32(4) & ~3u, pattern = ARG_U32(5);
    for (uint32_t i = 0; i < len; i += 4) Store32(dst + i, pattern);
    RET(0);
}

WOLF_IMPORT(RtlNtStatusToDosError)
{
    uint32_t s = ARG_U32(3);
    switch (s)
    {
    case STATUS_SUCCESS: RET(0);
    case STATUS_OBJECT_NAME_NOT_FOUND: case STATUS_NO_SUCH_FILE: RET(ERROR_FILE_NOT_FOUND);
    case STATUS_OBJECT_PATH_NOT_FOUND: RET(ERROR_PATH_NOT_FOUND);
    case STATUS_ACCESS_DENIED: RET(ERROR_ACCESS_DENIED);
    case STATUS_INVALID_HANDLE: RET(ERROR_INVALID_HANDLE);
    case STATUS_NO_MORE_FILES: RET(ERROR_NO_MORE_FILES);
    case STATUS_OBJECT_NAME_COLLISION: RET(ERROR_ALREADY_EXISTS);
    case STATUS_END_OF_FILE: RET(38); // ERROR_HANDLE_EOF
    case STATUS_PENDING: RET(ERROR_IO_PENDING);
    case STATUS_TIMEOUT: RET(0x5B4); // ERROR_TIMEOUT
    case STATUS_BUFFER_TOO_SMALL: RET(ERROR_INSUFFICIENT_BUFFER);
    case STATUS_INVALID_PARAMETER: RET(ERROR_INVALID_PARAMETER);
    case STATUS_NO_MEMORY: RET(8);
    default:
        if ((s & 0xFFFF0000) == 0x80070000) RET(s & 0xFFFF);
        RET(ERROR_FUNCTION_FAILED);
    }
}

// ------------------------------------------------------------------ Xex / Ex / Hal / Io

WOLF_IMPORT(RtlImageXexHeaderField)
{
    // (xex_header_base, key) -> value or pointer
    uint32_t key = ARG_U32(4);
    bool found;
    uint32_t v = XexHeaderField(key, found);
    if (!found) RET(0);
    if ((key & 0xFF) == 0x00) RET(v);     // value stored directly
    if ((key & 0xFF) == 0x01) RET(v);     // single dword value
    RET(g_module.headerAddress + v);      // pointer into the header
}

WOLF_IMPORT(XexCheckExecutablePrivilege)
{
    bool found;
    uint32_t flags = XexHeaderField(0x00030000, found);
    uint32_t bit = ARG_U32(3);
    RET(found && bit < 32 ? (flags >> bit) & 1 : 0);
}

namespace wolf
{
    const char* ExportNameForOrdinal(bool xam, uint32_t ordinal);
    uint32_t ExportAddress(const std::string& name);
    static uint32_t s_xamModule = 0, s_kernelModule = 0;

    static uint32_t SystemModuleHandle(const std::string& lower)
    {
        if (lower.find("xam") != std::string::npos)
        {
            if (!s_xamModule) s_xamModule = KernelAlloc(0x80);
            return s_xamModule;
        }
        if (lower.find("xboxkrnl") != std::string::npos)
        {
            if (!s_kernelModule) s_kernelModule = KernelAlloc(0x80);
            return s_kernelModule;
        }
        return 0;
    }
}

WOLF_IMPORT(XexGetModuleHandle)
{
    // (module_name, handle_ptr)
    std::string name = LoadString(ARG_U32(3));
    std::string lower;
    for (char c : name) lower.push_back(char(tolower(uint8_t(c))));
    if (ARG_U32(3) == 0 || lower == "default.xex" || lower == "tungsten.xex")
    {
        Store32(ARG_U32(4), g_module.ldrEntry);
        RET(STATUS_SUCCESS);
    }
    if (uint32_t h = SystemModuleHandle(lower))
    {
        Store32(ARG_U32(4), h);
        RET(STATUS_SUCCESS);
    }
    LOGW("XexGetModuleHandle(%s) - module not available", name.c_str());
    Store32(ARG_U32(4), 0);
    RET(STATUS_UNSUCCESSFUL);
}

WOLF_IMPORT(XexGetProcedureAddress)
{
    // (module_handle, ordinal, out_ptr)
    uint32_t module = ARG_U32(3), ordinal = ARG_U32(4);
    const char* name = nullptr;
    if (module && module == s_xamModule) name = ExportNameForOrdinal(true, ordinal);
    else if (module && module == s_kernelModule) name = ExportNameForOrdinal(false, ordinal);
    if (!name)
    {
        LOGW("XexGetProcedureAddress(%08X, ordinal %u) not found", module, ordinal);
        if (ARG_U32(5)) Store32(ARG_U32(5), 0);
        RET(STATUS_PROCEDURE_NOT_FOUND);
    }
    uint32_t address = ExportAddress(name);
    LOGI("XexGetProcedureAddress: %s (ordinal %u) -> %08X", name, ordinal, address);
    if (ARG_U32(5)) Store32(ARG_U32(5), address);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(XexLoadImage)
{
    // (module_name, type_flags, version, handle_ptr)
    std::string name = LoadString(ARG_U32(3));
    std::string lower;
    for (char c : name) lower.push_back(char(tolower(uint8_t(c))));
    if (uint32_t h = SystemModuleHandle(lower))
    {
        if (ARG_U32(6)) Store32(ARG_U32(6), h);
        RET(STATUS_SUCCESS);
    }
    LOGW("XexLoadImage(%s) not supported", name.c_str());
    RET(STATUS_NOT_SUPPORTED);
}

WOLF_IMPORT(XexUnloadImage) { RET(STATUS_SUCCESS); }

WOLF_IMPORT(ExGetXConfigSetting)
{
    // (category, setting, buffer, buffer_size, required_size_ptr)
    uint16_t category = uint16_t(ARG_U32(3)), setting = uint16_t(ARG_U32(4));
    uint32_t buf = ARG_U32(5), size = ARG_U32(6);
    uint32_t value = 0, valueSize = 4;
    switch ((category << 16) | setting)
    {
    case 0x00030009: value = 1; break;           // user language: English
    case 0x00030007: value = 0x00040000; break;  // user video flags: widescreen
    case 0x00030005: value = 1; break;           // retail flags
    case 0x00020003: value = 0x00010000; break;  // game region (NTSC/U)
    case 0x00030001: value = 0; break;           // time zone bias
    default: value = 0; break;
    }
    if (ARG_U32(7)) Store16(ARG_U32(7), uint16_t(valueSize));
    if (buf && size >= valueSize)
    {
        memset(Host(buf), 0, size);
        if (valueSize == 4) Store32(buf, value);
    }
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(ExRegisterTitleTerminateNotification) { RET(0); }

WOLF_IMPORT(HalReturnToFirmware)
{
    LOGI("HalReturnToFirmware(%u) - title requested exit", ARG_U32(3));
    ThreadsRequestExit(0);
    ThreadExitCurrent(0);
}

WOLF_IMPORT(IoCreateDevice) { LOGW("IoCreateDevice not supported"); RET(STATUS_NOT_SUPPORTED); }
WOLF_IMPORT(IoDeleteDevice) { RET(0); }
WOLF_IMPORT(IoCompleteRequest) { RET(0); }
WOLF_IMPORT(IoInvalidDeviceRequest) { RET(STATUS_NOT_SUPPORTED); }
WOLF_IMPORT(IoCheckShareAccess) { RET(STATUS_SUCCESS); }
WOLF_IMPORT(IoSetShareAccess) { RET(0); }
WOLF_IMPORT(IoRemoveShareAccess) { RET(0); }
WOLF_IMPORT(StfsCreateDevice) { LOGW("StfsCreateDevice not supported"); RET(STATUS_NOT_SUPPORTED); }
WOLF_IMPORT(StfsControlDevice) { RET(STATUS_NOT_SUPPORTED); }

// ------------------------------------------------------------------ crypto

WOLF_IMPORT(XeCryptSha)
{
    // (input1, size1, input2, size2, input3, size3, output, output_size)
    sha1::SHA1 sha;
    if (ARG_U32(3) && ARG_U32(4)) sha.processBytes(Host(ARG_U32(3)), ARG_U32(4));
    if (ARG_U32(5) && ARG_U32(6)) sha.processBytes(Host(ARG_U32(5)), ARG_U32(6));
    if (ARG_U32(7) && ARG_U32(8)) sha.processBytes(Host(ARG_U32(7)), ARG_U32(8));
    uint8_t digest[20];
    sha.finalize(digest);
    memcpy(Host(ARG_U32(9)), digest, std::min<uint32_t>(20, ARG_U32(10)));
    RET(0);
}

WOLF_IMPORT(XeKeysConsolePrivateKeySign) { memset(Host(ARG_U32(4)), 0, 0x228); RET(1); }
WOLF_IMPORT(XeKeysConsoleSignatureVerification) { if (ARG_U32(5)) Store32(ARG_U32(5), 0); RET(1); }
