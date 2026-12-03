#pragma once

#include <cstdint>
#include <atomic>

namespace wolf
{
    struct GpuState
    {
        uint32_t ringBase = 0;          // guest address of the PM4 ring buffer
        uint32_t ringSizeDwords = 0;
        uint32_t rptr = 0;
        uint32_t rptrWriteback = 0;
        uint32_t interruptCallback = 0, interruptData = 0;
        std::atomic<uint64_t> swapCounter{ 0 };
        std::atomic<uint64_t> frameCount{ 0 };
        std::atomic<uint64_t> vblankCount{ 0 };
        std::atomic<uint64_t> drawCount{ 0 };
        bool unknownOpcodes[128] = {};
    };

    extern GpuState g_gpu;

    uint32_t GpuReadRegister(uint32_t index);
    void GpuWriteRegister(uint32_t index, uint32_t value);
    uint32_t GpuPhysToGuest(uint32_t phys);
}
