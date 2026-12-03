// Guest address space: 4 GB reserved on the host, guest address = offset into it.
#pragma once

#include <cstdint>
#include <map>
#include <mutex>

namespace wolf
{
    // Layout (Xbox 360 conventions):
    //   0x40000000 - 0x7EFFFFFF  virtual allocations (NtAllocateVirtualMemory, stacks, pools)
    //   0x7FC80000 - 0x7FCFFFFF  GPU register file (MMIO, backed by plain memory)
    //   0x82000000 - ...         executable image + recompiled function table
    //   0xA0000000 - 0xBFFFFFFF  physical allocations (MmAllocatePhysicalMemoryEx)
    constexpr uint32_t kVirtualHeapBase  = 0x40000000;
    constexpr uint32_t kVirtualHeapEnd   = 0x7F000000;
    constexpr uint32_t kMmioBase         = 0x7F000000;   // MMIO window (GPU, XMA/APU ...) backed by memory
    constexpr uint32_t kMmioSize         = 0x01000000;
    constexpr uint32_t kGpuRegisterBase  = 0x7FC80000;
    constexpr uint32_t kGpuRegisterSize  = 0x00080000;
    constexpr uint32_t kPhysicalHeapBase = 0xA0000000;
    constexpr uint32_t kPhysicalHeapEnd  = 0xC0000000;

    bool MemoryInit();
    void MemoryCommit(uint32_t address, uint32_t size);

    class GuestHeap
    {
    public:
        void Init(uint32_t base, uint32_t end, uint32_t pageSize);
        uint32_t Alloc(uint32_t size, uint32_t alignment = 0, bool zero = true);
        uint32_t AllocAt(uint32_t address, uint32_t size);   // 0 on failure
        void Free(uint32_t address);
        uint32_t SizeOf(uint32_t address);                    // size of the allocation starting at address
        bool Find(uint32_t address, uint32_t& base, uint32_t& size); // allocation containing address
        uint64_t UsedBytes();
        uint32_t base() const { return m_base; }
        uint32_t end() const { return m_end; }

    private:
        std::mutex m_mutex;
        uint32_t m_base = 0, m_end = 0, m_pageSize = 0x1000;
        std::map<uint32_t, uint32_t> m_free;   // address -> size
        std::map<uint32_t, uint32_t> m_used;   // address -> size
        uint64_t m_usedBytes = 0;
    };

    extern GuestHeap g_virtualHeap;
    extern GuestHeap g_physicalHeap;

    // Small convenience allocator for kernel structures (zeroed, 16 byte aligned).
    uint32_t KernelAlloc(uint32_t size);
    void KernelFree(uint32_t address);
}
