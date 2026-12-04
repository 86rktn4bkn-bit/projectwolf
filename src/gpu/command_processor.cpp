// Xenos GPU front end: consumes the PM4 ring buffer written by the title's Direct3D library,
// performs memory/register side effects (fences, scratch registers, waits) and triggers the
// graphics interrupt callback. Draw packets are forwarded to the renderer (gpu/renderer.h).
#include "../kernel/kernel.h"
#include "../core/platform.h"
#include "gpu.h"
#include "renderer.h"

#include <thread>

namespace wolf
{
    GpuState g_gpu;

    static void* s_cpThread = nullptr;
    static void* s_vsyncThread = nullptr;
    static std::atomic<bool> s_running{ false };

    uint32_t GpuReadRegister(uint32_t index) { return Load32(kGpuRegisterBase + index * 4); }
    void GpuWriteRegisterRaw(uint32_t index, uint32_t value) { Store32(kGpuRegisterBase + index * 4, value); }

    uint32_t GpuPhysToGuest(uint32_t phys)
    {
        if (phys >= 0xA0000000) return phys;             // already a guest virtual address
        return kPhysicalHeapBase + (phys & 0x1FFFFFFF);
    }

    static uint32_t SwapEndian(uint32_t v, uint32_t endian)
    {
        switch (endian & 3)
        {
        case 1: return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);   // 8in16
        case 2: return ByteSwap(v);                                          // 8in32
        case 3: return (v << 16) | (v >> 16);                                // 16in32
        default: return v;
        }
    }

    // The GPU is little-endian: memory receives the value swapped according to the endian mode
    // encoded in the low two address bits (2 = 8in32 yields big-endian data for the CPU).
    static void WriteMemory(uint32_t addressWithEndian, uint32_t value)
    {
        LOGT("GPU mem write %08X = %08X", addressWithEndian, value);
        uint32_t addr = GpuPhysToGuest(addressWithEndian & ~3u);
        uint32_t raw = SwapEndian(value, addressWithEndian & 3);
        memcpy(Host(addr), &raw, 4);
    }

    static uint32_t ReadMemory(uint32_t addressWithEndian)
    {
        uint32_t addr = GpuPhysToGuest(addressWithEndian & ~3u);
        uint32_t raw;
        memcpy(&raw, Host(addr), 4);
        return SwapEndian(raw, addressWithEndian & 3);
    }

    void GpuWriteRegister(uint32_t index, uint32_t value)
    {
        if (g_logLevel <= LogLevel::Trace && ((index >= 0x0578 && index <= 0x057F) || index == 0x01DC || index == 0x01DD))
            LOGT("GPU reg %04X = %08X", index, value);
        GpuWriteRegisterRaw(index, value);
        if (index >= 0x0578 && index <= 0x057F)
        {
            // SCRATCH_REGn with write-back to memory
            uint32_t n = index - 0x0578;
            uint32_t mask = GpuReadRegister(0x01DC);
            if (mask & (1u << n))
            {
                uint32_t addr = GpuReadRegister(0x01DD);
                Store32(GpuPhysToGuest(addr + n * 4), value);
                LOGT("GPU scratch write-back %08X = %08X", GpuPhysToGuest(addr + n * 4), value);
            }
        }
        else if (index == 0x0A31) // COHER_STATUS_HOST
        {
            if (value & 0x80000000) GpuWriteRegisterRaw(index, value & ~0x80000000u);
        }
        RendererOnRegisterWrite(index, value);
    }

    // The Direct3D interrupt handler uses the current processor number (PCR+0x10C) to find the
    // callback slot that belongs to that hardware thread.
    static void DispatchInterrupt(uint32_t source, uint32_t cpu = 2)
    {
        if (!g_gpu.interruptCallback || !t_currentThread) return;
        Store8(t_currentThread->pcr + 0x10C, uint8_t(cpu));
        GuestInvoke(g_gpu.interruptCallback, { source, g_gpu.interruptData });
    }

    static bool EvaluateCondition(uint32_t function, uint32_t value, uint32_t ref)
    {
        switch (function & 7)
        {
        case 0: return true;
        case 1: return value < ref;
        case 2: return value <= ref;
        case 3: return value == ref;
        case 4: return value != ref;
        case 5: return value >= ref;
        case 6: return value > ref;
        default: return true;
        }
    }

    struct PacketReader
    {
        uint32_t base, size, pos; // guest addresses, size/pos in dwords; size 0 = ring buffer
        bool ring;
        uint32_t Read()
        {
            uint32_t v = Load32(base + pos * 4);
            pos = ring ? (pos + 1) & (size - 1) : pos + 1;
            return v;
        }
    };

    static void ExecuteBuffer(uint32_t address, uint32_t dwords, int depth);

    // Executes one packet. Returns false if the reader must stop (unknown packet).
    static bool ExecutePacket(PacketReader& r, int depth)
    {
        uint32_t header = r.Read();
        if (header == 0 || header == 0xCDCDCDCD) return true;
        uint32_t type = header >> 30;
        switch (type)
        {
        case 0:
        {
            uint32_t count = ((header >> 16) & 0x3FFF) + 1;
            uint32_t index = header & 0x7FFF;
            bool oneReg = (header >> 15) & 1;
            for (uint32_t i = 0; i < count; i++)
                GpuWriteRegister(oneReg ? index : index + i, r.Read());
            return true;
        }
        case 1:
        {
            uint32_t a = header & 0x7FF, b = (header >> 11) & 0x7FF;
            GpuWriteRegister(a, r.Read());
            GpuWriteRegister(b, r.Read());
            return true;
        }
        case 2:
            return true;
        }

        uint32_t opcode = (header >> 8) & 0x7F;
        uint32_t count = ((header >> 16) & 0x3FFF) + 1;
        std::vector<uint32_t> d(count);
        for (uint32_t i = 0; i < count; i++) d[i] = r.Read();
        if (g_logLevel <= LogLevel::Trace && opcode != 0x2D && opcode != 0x55 && opcode != 0x22 && opcode != 0x36)
            LOGT("PM4 %02X [%u] %08X %08X %08X %08X", opcode, count, d[0], count > 1 ? d[1] : 0, count > 2 ? d[2] : 0, count > 3 ? d[3] : 0);

        switch (opcode)
        {
        case 0x10: // NOP
        case 0x48: // ME_INIT
        case 0x3B: // INVALIDATE_STATE
        case 0x26: // WAIT_FOR_IDLE
        case 0x50: case 0x51: case 0x60: case 0x61: case 0x62: case 0x63: // bin masks/selects
        case 0x5E: // CONTEXT_UPDATE
            break;

        case 0x37: // INDIRECT_BUFFER_PFD
        case 0x3F: // INDIRECT_BUFFER
            if (depth < 4) ExecuteBuffer(GpuPhysToGuest(d[0]), d[1] & 0xFFFFF, depth + 1);
            break;

        case 0x3C: // WAIT_REG_MEM
        {
            uint32_t info = d[0], poll = d[1], ref = d[2], mask = d[3];
            auto start = std::chrono::steady_clock::now();
            for (;;)
            {
                uint32_t value = (info & 0x10) ? ReadMemory(poll) : GpuReadRegister(poll & 0x7FFF);
                if (EvaluateCondition(info, value & mask, ref)) break;
                if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(500))
                {
                    LOGW("GPU WAIT_REG_MEM timed out (info %08X %s %08X value %08X mask %08X ref %08X)", info, (info & 0x10) ? "mem" : "reg", poll, value, mask, ref);
                    if (info & 0x10)
                    {
                        uint32_t g = GpuPhysToGuest(poll & ~3u) & ~0x1Fu;
                        LOGW("  block %08X: %08X %08X %08X %08X %08X %08X %08X %08X", g, Load32(g), Load32(g + 4), Load32(g + 8), Load32(g + 12),
                             Load32(g + 16), Load32(g + 20), Load32(g + 24), Load32(g + 28));
                    }
                    break;
                }
                if (!s_running) return false;
                std::this_thread::yield();
            }
            break;
        }

        case 0x45: // COND_WRITE
        {
            uint32_t info = d[0], poll = d[1], ref = d[2], mask = d[3], writeAddr = d[4], data = d[5];
            uint32_t value = (info & 0x10) ? ReadMemory(poll) : GpuReadRegister(poll & 0x7FFF);
            if (EvaluateCondition(info, value & mask, ref))
            {
                if (info & 0x100) WriteMemory(writeAddr, data);
                else GpuWriteRegister(writeAddr & 0x7FFF, data);
            }
            break;
        }

        case 0x21: // REG_RMW
        {
            uint32_t info = d[0];
            uint32_t reg = info & 0x1FFF;
            uint32_t andMask = (info & 0x80000000) ? GpuReadRegister(d[1] & 0x1FFF) : d[1];
            uint32_t orMask = (info & 0x40000000) ? GpuReadRegister(d[2] & 0x1FFF) : d[2];
            GpuWriteRegister(reg, (GpuReadRegister(reg) & andMask) | orMask);
            break;
        }

        case 0x3D: // MEM_WRITE
        {
            uint32_t addr = d[0];
            for (uint32_t i = 1; i < count; i++) WriteMemory(addr + (i - 1) * 4, d[i]);
            break;
        }

        case 0x3E: // REG_TO_MEM
            WriteMemory(d[1], GpuReadRegister(d[0] & 0x7FFF));
            break;

        case 0x46: // EVENT_WRITE
            GpuWriteRegister(0x21F9, d[0] & 0x3F); // VGT_EVENT_INITIATOR
            break;

        case 0x58: // EVENT_WRITE_SHD
        {
            uint32_t initiator = d[0], addr = d[1], value = d[2];
            GpuWriteRegister(0x21F9, initiator & 0x3F);
            WriteMemory(addr, (initiator >> 31) ? uint32_t(g_gpu.swapCounter.load()) : value);
            break;
        }

        case 0x59: // EVENT_WRITE_EXT
        {
            uint32_t addr = GpuPhysToGuest(d[1] & ~3u);
            static const uint16_t extents[] = { 0, 1280 / 8, 0, 720 / 8, 0, 1 };
            for (int i = 0; i < 6; i++) Store16(addr + i * 2, extents[i]);
            break;
        }

        case 0x5B: // EVENT_WRITE_ZPD
        {
            // Occlusion queries: D3D writes 0xFFFFFEED into the sample count block on query end and
            // the renderer thread spins until the GPU overwrote it (the level hung on this).
            // Report a fixed number of visible samples, like real hardware would after the draw.
            GpuWriteRegister(0x21F9, d[0] & 0x3F);
            uint32_t sampleAddr = GpuReadRegister(0x2325);          // RB_SAMPLE_COUNT_ADDR (found by scanning)
            if (!sampleAddr) break;
            uint32_t a = GpuPhysToGuest(sampleAddr & ~3u);
            constexpr uint32_t kQueryFinished = 0xFFFFFEED;
            // { Total_A, Total_B, ZFail_A, ZFail_B, ZPass_A, ZPass_B, StencilFail_A, StencilFail_B }
            bool endZPass = Load32(a + 16) == kQueryFinished && Load32(a + 20) == kQueryFinished;
            bool endZFail = Load32(a + 8) == kQueryFinished && Load32(a + 12) == kQueryFinished;
            for (uint32_t i = 0; i < 8; i++) Store32(a + i * 4, 0);
            if (endZPass || endZFail)
            {
                constexpr uint32_t kFakeSamples = 1000;
                Store32(a + 16, kFakeSamples);
                Store32(a + 0, kFakeSamples);
            }
            break;
        }

        case 0x54: // INTERRUPT (one call per CPU bit)
            for (uint32_t cpu = 0; cpu < 6; cpu++)
                if (d[0] & (1u << cpu)) DispatchInterrupt(1, cpu);
            break;

        case 0x2D: // SET_CONSTANT
        {
            uint32_t offsetType = d[0];
            uint32_t index = offsetType & 0x7FF;
            uint32_t type = (offsetType >> 16) & 0xFF;
            static const uint32_t bases[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
            uint32_t base = type < 5 ? bases[type] : 0x2000;
            for (uint32_t i = 1; i < count; i++) GpuWriteRegister(base + index + i - 1, d[i]);
            break;
        }

        case 0x55: // SET_CONSTANT2
        {
            uint32_t index = d[0] & 0xFFFF;
            for (uint32_t i = 1; i < count; i++) GpuWriteRegister(index + i - 1, d[i]);
            break;
        }

        case 0x56: // SET_SHADER_CONSTANTS
        {
            uint32_t index = d[0] & 0xFFFF;
            for (uint32_t i = 1; i < count; i++) GpuWriteRegister(index + i - 1, d[i]);
            break;
        }

        case 0x2F: // LOAD_ALU_CONSTANT
        {
            uint32_t addr = GpuPhysToGuest(d[0] & 0x3FFFFFFF);
            uint32_t offsetType = d[1];
            uint32_t index = offsetType & 0x7FF;
            uint32_t type = (offsetType >> 16) & 0xFF;
            static const uint32_t bases[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
            uint32_t base = type < 5 ? bases[type] : 0x2000;
            uint32_t n = d[2] & 0xFFF;
            for (uint32_t i = 0; i < n; i++) GpuWriteRegister(base + index + i, Load32(addr + i * 4));
            break;
        }

        case 0x27: // IM_LOAD
            RendererLoadShader(d[0] & 3, GpuPhysToGuest(d[0] & ~3u), (d[1] & 0xFFFF), nullptr);
            break;

        case 0x2B: // IM_LOAD_IMMEDIATE
            RendererLoadShader(d[0] & 3, 0, d[1] & 0xFFFF, count > 2 ? &d[2] : nullptr);
            break;

        case 0x22: // DRAW_INDX
        case 0x36: // DRAW_INDX_2
            g_gpu.drawCount++;
            RendererDraw(opcode, d.data(), count);
            break;

        case 0x64: // our swap marker written by VdSwap
            g_gpu.swapCounter++;
            g_gpu.frameCount++;
            RendererPresent(d.size() > 1 ? d[1] : 0, d.size() > 2 ? d[2] : 0, d.size() > 3 ? d[3] : 0);
            break;

        default:
            if (!g_gpu.unknownOpcodes[opcode])
            {
                g_gpu.unknownOpcodes[opcode] = true;
                LOGI("GPU: unhandled PM4 opcode %02X (count %u)", opcode, count);
            }
            break;
        }
        return true;
    }

    static void ExecuteBuffer(uint32_t address, uint32_t dwords, int depth)
    {
        if (g_logLevel <= LogLevel::Trace && dwords <= 16)
        {
            std::string dump;
            char tmp[16];
            for (uint32_t i = 0; i < dwords; i++) { snprintf(tmp, sizeof(tmp), " %08X", Load32(address + i * 4)); dump += tmp; }
            LOGT("IB %08X:%s", address, dump.c_str());
        }
        PacketReader r{ address, dwords, 0, false };
        while (r.pos < dwords)
            if (!ExecutePacket(r, depth)) break;
    }

    static void CommandProcessorThread()
    {
        GuestThread* t = ThreadCreateHelper("GPU command processor");
        (void)t;
        while (s_running)
        {
            if (!g_gpu.ringBase)
            {
                PlatformSleepMs(1);
                continue;
            }
            uint32_t wptr = GpuReadRegister(0x01C5) & (g_gpu.ringSizeDwords - 1);
            if (wptr == g_gpu.rptr)
            {
                // CPU-side writes of COHER_STATUS_HOST are acknowledged here as well
                uint32_t coher = GpuReadRegister(0x0A31);
                if (coher & 0x80000000) GpuWriteRegisterRaw(0x0A31, coher & ~0x80000000u);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }
            PacketReader r{ g_gpu.ringBase, g_gpu.ringSizeDwords, g_gpu.rptr, true };
            while (r.pos != wptr && s_running)
            {
                if (!ExecutePacket(r, 0)) break;
                g_gpu.rptr = r.pos;
                GpuWriteRegisterRaw(0x01C4, g_gpu.rptr); // CP_RB_RPTR
                if (g_gpu.rptrWriteback) Store32(g_gpu.rptrWriteback, g_gpu.rptr);
            }
        }
    }

    // Status registers the CPU polls directly (values as reported by real hardware / Xenia).
    static void RefreshStatusRegisters()
    {
        GpuWriteRegisterRaw(0x0F00, 0x08100748);  // RB_EDRAM_TIMING
        GpuWriteRegisterRaw(0x0F01, 0x0000200E);  // RB_BC_CONTROL
        GpuWriteRegisterRaw(0x194C, 0x000002D0);  // D1MODE_V_COUNTER
        GpuWriteRegisterRaw(0x1951, 0x00000001);  // display interrupt status: vblank
        GpuWriteRegisterRaw(0x1961, 0x050002D0);  // D1MODE_VIEWPORT_SIZE 1280x720
    }

    static void VsyncThread()
    {
        ThreadCreateHelper("GPU vsync");
        auto next = std::chrono::steady_clock::now();
        uint64_t lastFrames = 0;
        auto lastReport = next;
        while (s_running)
        {
            next += std::chrono::microseconds(16667);
            std::this_thread::sleep_until(next);
            g_gpu.vblankCount++;
            RefreshStatusRegisters();
            DispatchInterrupt(0);
            auto now = std::chrono::steady_clock::now();
            if (now - lastReport > std::chrono::seconds(5))
            {
                double secs = std::chrono::duration<double>(now - lastReport).count();
                LOGI("GPU: %.1f fps, %llu draws total", (g_gpu.frameCount - lastFrames) / secs, (unsigned long long)g_gpu.drawCount.load());
                lastFrames = g_gpu.frameCount;
                lastReport = now;
            }
        }
    }

    void GpuInit()
    {
        RefreshStatusRegisters();
        s_running = true;
        s_cpThread = PlatformCreateThread(CommandProcessorThread, 64ull << 20);
        s_vsyncThread = PlatformCreateThread(VsyncThread, 64ull << 20);
    }

    void GpuShutdown()
    {
        s_running = false;
    }
}

using namespace wolf;

// ------------------------------------------------------------------ Vd* imports

WOLF_IMPORT(VdInitializeEngines) { RET(1); }
WOLF_IMPORT(VdShutdownEngines) { RET(0); }
WOLF_IMPORT(VdIsHSIOTrainingSucceeded) { RET(1); }
WOLF_IMPORT(VdRetrainEDRAM) { RET(0); }
WOLF_IMPORT(VdRetrainEDRAMWorker) { RET(0); }
WOLF_IMPORT(VdEnableDisableClockGating) { RET(0); }
WOLF_IMPORT(VdCallGraphicsNotificationRoutines) { RET(0); }
WOLF_IMPORT(VdQueryVideoFlags) { RET(7); }
WOLF_IMPORT(VdSetDisplayMode) { RET(0); }
WOLF_IMPORT(VdSetDisplayModeOverride) { RET(0); }

WOLF_IMPORT(VdGetCurrentDisplayGamma)
{
    Store32(ARG_U32(3), 2);
    StoreF32(ARG_U32(4), 2.22222233f);
    RET(0);
}

WOLF_IMPORT(VdQueryVideoMode)
{
    uint32_t m = ARG_U32(3);
    memset(Host(m), 0, 0x30);
    Store32(m + 0x00, 1280);
    Store32(m + 0x04, 720);
    Store32(m + 0x08, 0);
    Store32(m + 0x0C, 1);
    Store32(m + 0x10, 1);
    StoreF32(m + 0x14, 60.0f);
    Store32(m + 0x18, 1);
    Store32(m + 0x1C, 0x4A);
    Store32(m + 0x20, 1);
    RET(0);
}

WOLF_IMPORT(VdGetCurrentDisplayInformation)
{
    uint32_t i = ARG_U32(3);
    memset(Host(i), 0, 0x58);
    Store16(i + 0x00, 1280);
    Store16(i + 0x02, 720);
    Store16(i + 0x08, 1280);
    Store16(i + 0x0A, 720);
    Store32(i + 0x0C, 1);
    Store16(i + 0x26, 1280);
    Store16(i + 0x28, 720);
    Store16(i + 0x2A, 1280);
    Store16(i + 0x2C, 720);
    Store32(i + 0x40, 60);
    Store16(i + 0x48, 320);
    Store16(i + 0x4A, 180);
    RET(0);
}

WOLF_IMPORT(VdPersistDisplay)
{
    if (ARG_U32(4)) Store32(ARG_U32(4), 0);
    RET(1);
}

WOLF_IMPORT(VdGetSystemCommandBuffer)
{
    Store32(ARG_U32(3), 0xBEEF0000);
    Store32(ARG_U32(4), 0xBEEF0001);
    RET(0);
}

WOLF_IMPORT(VdSetSystemCommandBufferGpuIdentifierAddress) { RET(0); }

WOLF_IMPORT(VdInitializeRingBuffer)
{
    // (ring_physical_address, log2_size_bytes)
    g_gpu.ringBase = GpuPhysToGuest(ARG_U32(3));
    // size_log2 is in units of 8 bytes (quad words), like the CP_RB_CNTL register field
    g_gpu.ringSizeDwords = (1u << (ARG_U32(4) + 3)) / 4;
    g_gpu.rptr = 0;
    LOGI("GPU ring buffer at %08X, %u dwords", g_gpu.ringBase, g_gpu.ringSizeDwords);
    RET(0);
}

WOLF_IMPORT(VdEnableRingBufferRPtrWriteBack)
{
    // (writeback_physical_address, log2_block_size)
    g_gpu.rptrWriteback = GpuPhysToGuest(ARG_U32(3));
    LOGI("GPU read pointer write-back at %08X", g_gpu.rptrWriteback);
    RET(0);
}

WOLF_IMPORT(VdInitializeScalerCommandBuffer)
{
    // (..., dest_ptr at arg 8) fill with type-2 NOPs
    uint32_t dest = Load32(ctx.r1.u32 + 0x54);
    if (dest) for (int i = 0; i < 0x1CC / 4; i++) Store32(dest + i * 4, 0x80000000);
    RET(0x1CC / 4);
}

WOLF_IMPORT(VdSetGraphicsInterruptCallback)
{
    g_gpu.interruptCallback = ARG_U32(3);
    g_gpu.interruptData = ARG_U32(4);
    LOGI("Graphics interrupt callback %08X (data %08X)", ARG_U32(3), ARG_U32(4));
    RET(0);
}

WOLF_IMPORT(VdSwap)
{
    // (buffer_ptr, fetch_ptr, unk, unk, unk, unk, frontbuffer_ptr, color_format_ptr, color_space_ptr, width_ptr, height_ptr)
    // (buffer_ptr, fetch_ptr, unk, system_cmd_buffer, unk, frontbuffer_ptr, format_ptr, color_space_ptr, width, height)
    uint32_t buffer = ARG_U32(3), fetch = ARG_U32(4);
    auto valueOrPointer = [](uint32_t v) { return v >= 0x10000 ? Load32(v) : v; };
    uint32_t frontbuffer = ARG_U32(8) >= 0x10000 ? Load32(ARG_U32(8)) : 0;
    uint32_t width = valueOrPointer(Load32(ctx.r1.u32 + 0x54));
    uint32_t height = valueOrPointer(Load32(ctx.r1.u32 + 0x5C));
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        LOGI("VdSwap: buffer %08X fetch %08X frontbuffer %08X %ux%u", buffer, fetch, frontbuffer, width, height);
    }
    (void)fetch;
    // 64 dwords reserved by the caller: our swap packet + NOP padding
    Store32(buffer, (3u << 30) | (62u << 16) | (0x64u << 8));
    Store32(buffer + 4, 0x53574150);   // 'SWAP'
    Store32(buffer + 8, frontbuffer);
    Store32(buffer + 12, width);
    Store32(buffer + 16, height);
    for (uint32_t i = 5; i < 64; i++) Store32(buffer + i * 4, 0);
    RET(0);
}
