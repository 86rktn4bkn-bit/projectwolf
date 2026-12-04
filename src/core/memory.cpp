#include "memory.h"
#include "guest.h"
#include "log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#else
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif

namespace wolf
{
    uint8_t* g_base = nullptr;
    GuestHeap g_virtualHeap;
    GuestHeap g_physicalHeap;

    // Physical memory (512 MB) is visible three times, like on the console: 0xA0000000 (64 KB
    // pages), 0xC0000000 (16 MB pages) and 0xE0000000 (4 KB pages) all show the same bytes.
    // Direct3D turns GPU addresses back into 0xC... pointers (occlusion query results).
    static constexpr uint32_t kPhysicalViews[] = { 0xA0000000, 0xC0000000, 0xE0000000 };
    static constexpr uint32_t kPhysicalSize = 0x20000000;
    static bool s_physicalMirrored = false;

#ifdef _WIN32
    static bool ReserveWithMirrors()
    {
        using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
        using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        auto va2 = kb ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2")) : nullptr;
        auto mv3 = kb ? reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kb, "MapViewOfFile3")) : nullptr;
        if (!va2 || !mv3) return false;   // older than Windows 10 1803
        auto* base = static_cast<uint8_t*>(va2(nullptr, nullptr, size_t(PPC_MEMORY_SIZE), MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (!base) return false;
        // split the placeholder into [0, A0000000) [A0..C0) [C0..E0) [E0..4G)
        bool ok = VirtualFree(base, kPhysicalViews[0], MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
                  VirtualFree(base + kPhysicalViews[0], kPhysicalSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
                  VirtualFree(base + kPhysicalViews[1], kPhysicalSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        HANDLE section = ok ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kPhysicalSize, nullptr) : nullptr;
        if (section)
        {
            for (uint32_t view : kPhysicalViews)
                ok = ok && mv3(section, GetCurrentProcess(), base + view, 0, kPhysicalSize, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) != nullptr;
            ok = ok && va2(GetCurrentProcess(), base, kPhysicalViews[0], MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) != nullptr;
        }
        if (!section || !ok)
        {
            LOGW("Physical memory mirrors could not be set up (error %lu)", GetLastError());
            return false;   // the address space leaks here, but this path should never be taken
        }
        g_base = base;
        return true;
    }
#endif

    bool MemoryInit()
    {
#ifdef _WIN32
        // Reserve only; ranges are committed when they are handed out. The first 64 KB stay
        // inaccessible so guest null pointer accesses crash instead of silently corrupting.
        s_physicalMirrored = ReserveWithMirrors();
        if (!s_physicalMirrored)
            g_base = static_cast<uint8_t*>(VirtualAlloc(nullptr, PPC_MEMORY_SIZE, MEM_RESERVE, PAGE_NOACCESS));
#else
        void* p = mmap(nullptr, PPC_MEMORY_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        g_base = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
        if (g_base)
        {
            int fd = int(syscall(SYS_memfd_create, "wolf-physical", 0u));
            if (fd >= 0 && ftruncate(fd, kPhysicalSize) == 0)
            {
                s_physicalMirrored = true;
                for (uint32_t view : kPhysicalViews)
                    if (mmap(g_base + view, kPhysicalSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
                        s_physicalMirrored = false;
            }
            if (fd >= 0) close(fd);
        }
#endif
        if (!g_base)
        {
            LOGE("Could not reserve 4 GB of address space for the guest");
            return false;
        }
        LOGI("Guest memory reserved at %p", (void*)g_base);

        g_virtualHeap.Init(kVirtualHeapBase, kVirtualHeapEnd, 0x1000);
        g_physicalHeap.Init(kPhysicalHeapBase, kPhysicalHeapEnd, 0x1000);
        MemoryCommit(kMmioBase, kMmioSize);
        // All of physical memory is always accessible on the console (Direct3D relies on page
        // granularity when it writes small textures), so the whole range is committed up front.
        if (s_physicalMirrored) LOGI("Physical memory mapped at A0000000, C0000000 and E0000000");
        else MemoryCommit(kPhysicalHeapBase, kPhysicalHeapEnd - kPhysicalHeapBase);
        return true;
    }

    void MemoryCommit(uint32_t address, uint32_t size)
    {
        if (!size) return;
        if (s_physicalMirrored && address >= kPhysicalViews[0]) return;   // section views are always committed
        uint64_t start = address & ~uint64_t(0xFFF);
        uint64_t end = (uint64_t(address) + size + 0xFFF) & ~uint64_t(0xFFF);
#ifdef _WIN32
        if (!VirtualAlloc(g_base + start, size_t(end - start), MEM_COMMIT, PAGE_READWRITE))
            LOGE("MemoryCommit failed at %08X size %X (error %lu)", address, size, GetLastError());
#else
        if (mprotect(g_base + start, size_t(end - start), PROT_READ | PROT_WRITE) != 0)
            LOGE("MemoryCommit failed at %08X size %X", address, size);
#endif
    }

    void GuestHeap::Init(uint32_t base, uint32_t end, uint32_t pageSize)
    {
        std::lock_guard lock(m_mutex);
        m_base = base;
        m_end = end;
        m_pageSize = pageSize;
        m_free.clear();
        m_used.clear();
        m_free[base] = end - base;
    }

    static uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

    uint32_t GuestHeap::Alloc(uint32_t size, uint32_t alignment, bool zero)
    {
        if (size == 0) size = 1;
        if (alignment < m_pageSize) alignment = m_pageSize;
        size = AlignUp(size, m_pageSize);

        uint32_t result = 0;
        {
            std::lock_guard lock(m_mutex);
            for (auto it = m_free.begin(); it != m_free.end(); ++it)
            {
                uint32_t blockStart = it->first, blockSize = it->second;
                uint64_t aligned = AlignUp(blockStart, alignment);
                if (aligned + size > uint64_t(blockStart) + blockSize) continue;

                m_free.erase(it);
                if (aligned > blockStart) m_free[blockStart] = uint32_t(aligned - blockStart);
                uint64_t tail = uint64_t(blockStart) + blockSize - (aligned + size);
                if (tail) m_free[uint32_t(aligned + size)] = uint32_t(tail);
                m_used[uint32_t(aligned)] = size;
                m_usedBytes += size;
                result = uint32_t(aligned);
                break;
            }
        }

        if (!result)
        {
            LOGE("Guest heap %08X exhausted (request %X bytes)", m_base, size);
            return 0;
        }
        MemoryCommit(result, size);
        if (zero) memset(g_base + result, 0, size);
        return result;
    }

    uint32_t GuestHeap::AllocAt(uint32_t address, uint32_t size)
    {
        address &= ~(m_pageSize - 1);
        size = AlignUp(size, m_pageSize);
        std::lock_guard lock(m_mutex);
        auto it = m_free.upper_bound(address);
        if (it == m_free.begin()) return 0;
        --it;
        uint32_t blockStart = it->first, blockSize = it->second;
        if (uint64_t(address) + size > uint64_t(blockStart) + blockSize) return 0;
        m_free.erase(it);
        if (address > blockStart) m_free[blockStart] = address - blockStart;
        uint64_t tail = uint64_t(blockStart) + blockSize - (uint64_t(address) + size);
        if (tail) m_free[address + size] = uint32_t(tail);
        m_used[address] = size;
        m_usedBytes += size;
        MemoryCommit(address, size);
        memset(g_base + address, 0, size);
        return address;
    }

    void GuestHeap::Free(uint32_t address)
    {
        std::lock_guard lock(m_mutex);
        auto it = m_used.find(address);
        if (it == m_used.end()) return;
        uint32_t start = it->first, size = it->second;
        m_used.erase(it);
        m_usedBytes -= size;

        // insert and coalesce
        auto next = m_free.lower_bound(start);
        if (next != m_free.end() && start + size == next->first)
        {
            size += next->second;
            next = m_free.erase(next);
        }
        if (next != m_free.begin())
        {
            auto prev = std::prev(next);
            if (prev->first + prev->second == start)
            {
                prev->second += size;
                return;
            }
        }
        m_free[start] = size;
    }

    uint32_t GuestHeap::SizeOf(uint32_t address)
    {
        std::lock_guard lock(m_mutex);
        auto it = m_used.find(address);
        return it == m_used.end() ? 0 : it->second;
    }

    bool GuestHeap::Find(uint32_t address, uint32_t& base, uint32_t& size)
    {
        std::lock_guard lock(m_mutex);
        auto it = m_used.upper_bound(address);
        if (it == m_used.begin()) return false;
        --it;
        if (address >= it->first && address < it->first + it->second)
        {
            base = it->first;
            size = it->second;
            return true;
        }
        return false;
    }

    uint64_t GuestHeap::UsedBytes()
    {
        std::lock_guard lock(m_mutex);
        return m_usedBytes;
    }

    // Kernel structures are small; carve them out of 64 KB virtual chunks.
    static std::mutex s_kernelMutex;
    static uint32_t s_kernelChunk = 0, s_kernelOffset = 0;
    static std::map<uint32_t, uint32_t> s_kernelBig;

    uint32_t KernelAlloc(uint32_t size)
    {
        size = (size + 15) & ~15u;
        std::lock_guard lock(s_kernelMutex);
        if (size > 0x8000)
        {
            uint32_t r = g_virtualHeap.Alloc(size);
            s_kernelBig[r] = size;
            return r;
        }
        if (!s_kernelChunk || s_kernelOffset + size > 0x10000)
        {
            s_kernelChunk = g_virtualHeap.Alloc(0x10000);
            s_kernelOffset = 0;
        }
        uint32_t r = s_kernelChunk + s_kernelOffset;
        s_kernelOffset += size;
        memset(g_base + r, 0, size);
        return r;
    }

    void KernelFree(uint32_t address)
    {
        // Large blocks came from the heap directly; small ones are leaked deliberately.
        std::lock_guard lock(s_kernelMutex);
        auto it = s_kernelBig.find(address);
        if (it == s_kernelBig.end()) return;
        s_kernelBig.erase(it);
        g_virtualHeap.Free(address);
    }
}
