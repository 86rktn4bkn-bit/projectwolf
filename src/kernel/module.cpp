// Loads Tungsten.xex into guest memory, fills the recompiled function table and binds kernel variables.
#include "kernel.h"
#include "../core/platform.h"

#include <image.h>
#include <xex.h>

#include <fstream>
#include <filesystem>
#include <thread>

namespace wolf
{
    ModuleInfo g_module;

    static uint32_t s_timeStampBundle = 0;

    uint32_t XexHeaderField(uint32_t key, bool& found)
    {
        found = false;
        const auto& h = g_module.header;
        if (h.size() < 24) return 0;
        auto rd = [&](size_t o) { return (uint32_t(h[o]) << 24) | (uint32_t(h[o + 1]) << 16) | (uint32_t(h[o + 2]) << 8) | h[o + 3]; };
        uint32_t count = rd(20);
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t k = rd(24 + i * 8), v = rd(28 + i * 8);
            if (k == key) { found = true; return v; }
        }
        return 0;
    }

    static uint32_t HeaderOffsetToGuest(uint32_t offset) { return g_module.headerAddress + offset; }

    bool LoadExecutable(const std::string& path)
    {
        std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
        if (!f)
        {
            LOGE("Cannot open %s", path.c_str());
            return false;
        }
        std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        LOGI("Loaded %s (%zu bytes)", path.c_str(), file.size());

        // Keep the raw header (everything before the PE data).
        uint32_t headerSize = (uint32_t(file[8]) << 24) | (uint32_t(file[9]) << 16) | (uint32_t(file[10]) << 8) | file[11];
        g_module.header.assign(file.begin(), file.begin() + headerSize);
        g_module.headerSize = headerSize;

        Image image = Image::ParseImage(file.data(), file.size());
        if (!image.data || image.size == 0)
        {
            LOGE("XEX could not be decrypted/decompressed");
            return false;
        }
        g_module.imageBase = uint32_t(image.base);
        g_module.imageSize = image.size;
        g_module.entryPoint = uint32_t(image.entry_point);
        if (image.base != PPC_IMAGE_BASE || image.size > PPC_IMAGE_SIZE)
            LOGW("Image base/size %08zX/%X differs from the recompiled layout %08llX/%llX", image.base, image.size,
                 (unsigned long long)PPC_IMAGE_BASE, (unsigned long long)PPC_IMAGE_SIZE);

        MemoryCommit(g_module.imageBase, g_module.imageSize);
        memcpy(Host(g_module.imageBase), image.data.get(), image.size);
        LOGI("Image %08X-%08X entry %08X", g_module.imageBase, g_module.imageBase + g_module.imageSize, g_module.entryPoint);

        // Recompiled function table directly behind the image.
        uint64_t tableBase = PPC_IMAGE_BASE + PPC_IMAGE_SIZE;
        uint64_t tableSize = PPC_CODE_SIZE * 2;
        MemoryCommit(uint32_t(tableBase), uint32_t(tableSize));
        size_t count = 0;
        for (size_t i = 0; PPCFuncMappings[i].guest != 0; i++)
        {
            if (PPCFuncMappings[i].host)
                PPC_LOOKUP_FUNC(g_base, PPCFuncMappings[i].guest) = PPCFuncMappings[i].host;
            count++;
        }
        LOGI("Function table: %zu recompiled functions", count);

        // XEX header copy in guest memory (RtlImageXexHeaderField, XexExecutableModuleHandle)
        g_module.headerAddress = KernelAlloc(headerSize);
        memcpy(Host(g_module.headerAddress), g_module.header.data(), headerSize);

        bool found;
        uint32_t tls = XexHeaderField(0x00020104, found);
        if (found)
        {
            g_module.tlsSlotCount = (uint32_t(file[tls]) << 24) | (uint32_t(file[tls + 1]) << 16) | (uint32_t(file[tls + 2]) << 8) | file[tls + 3];
            g_module.tlsRawAddress = Load32(HeaderOffsetToGuest(tls + 4));
            g_module.tlsDataSize = Load32(HeaderOffsetToGuest(tls + 8));
            g_module.tlsRawSize = Load32(HeaderOffsetToGuest(tls + 12));
            LOGI("TLS: %u slots, raw %08X, data size %X, raw size %X", g_module.tlsSlotCount, g_module.tlsRawAddress,
                 g_module.tlsDataSize, g_module.tlsRawSize);
        }
        uint32_t stack = XexHeaderField(0x00020200, found);
        if (found) g_module.defaultStackSize = stack;

        uint32_t exec = XexHeaderField(0x00040006, found);
        if (found)
        {
            g_module.executionIdAddress = KernelAlloc(0x18);
            memcpy(Host(g_module.executionIdAddress), g_module.header.data() + exec, 0x18);
            g_module.titleId = Load32(g_module.executionIdAddress + 0x0C);
            LOGI("Title ID %08X", g_module.titleId);
        }

        // X_LDR_DATA_TABLE_ENTRY for the executable
        g_module.ldrEntry = KernelAlloc(0x80);
        uint32_t e = g_module.ldrEntry;
        for (uint32_t o = 0; o < 0x18; o += 8) { Store32(e + o, e + o); Store32(e + o + 4, e + o); }
        Store32(e + 0x18, g_module.imageBase);
        Store32(e + 0x1C, g_module.imageBase);
        Store32(e + 0x20, g_module.imageSize);
        Store32(e + 0x3C, g_module.entryPoint);
        Store16(e + 0x40, 1);
        Store32(e + 0x58, g_module.headerAddress);

        // Imports: fill IAT slots and kernel variables.
        uint32_t imp = XexHeaderField(0x000103FF, found);
        if (found)
        {
            auto rd32 = [&](size_t o) { return (uint32_t(file[o]) << 24) | (uint32_t(file[o + 1]) << 16) | (uint32_t(file[o + 2]) << 8) | file[o + 3]; };
            auto rd16 = [&](size_t o) { return uint16_t((file[o] << 8) | file[o + 1]); };
            uint32_t stringTableSize = rd32(imp + 4);
            uint32_t numLibraries = rd32(imp + 8);
            std::vector<std::string> names;
            size_t p = imp + 12, end = p + stringTableSize;
            while (p < end && names.size() < numLibraries)
            {
                std::string s(reinterpret_cast<const char*>(&file[p]));
                names.push_back(s);
                p += (s.size() + 1 + 3) & ~size_t(3);
            }
            size_t lib = imp + 12 + stringTableSize;
            std::vector<std::pair<uint32_t, uint32_t>> variableSlots; // slot address, ordinal
            std::vector<uint32_t> libraryOfSlot;
            for (uint32_t l = 0; l < numLibraries; l++)
            {
                uint32_t size = rd32(lib);
                uint16_t nameIndex = rd16(lib + 0x24);
                uint16_t numImports = rd16(lib + 0x26);
                std::vector<uint32_t> records;
                for (uint32_t i = 0; i < numImports; i++) records.push_back(rd32(lib + 0x28 + i * 4));

                for (size_t i = 0; i < records.size(); i++)
                {
                    uint32_t rec = records[i];
                    uint32_t word = Load32(rec);
                    if (word == 0x60000000) continue; // function thunk, already patched by the loader
                    // XenonUtils byte swapped the record in place.
                    uint32_t orig = ByteSwap(word);
                    uint16_t ordinal = uint16_t(orig & 0xFFFF);
                    bool isFunctionSlot = (i + 1 < records.size()) && Load32(records[i + 1]) == 0x60000000;
                    if (isFunctionSlot)
                        Store32(rec, records[i + 1]);     // slot -> thunk
                    else
                    {
                        variableSlots.push_back({ rec, ordinal });
                        libraryOfSlot.push_back(nameIndex);
                    }
                }
                lib += size;
            }
            KernelBindImportVariables(variableSlots, names, libraryOfSlot);
        }
        return true;
    }

    static uint32_t MakeVar(uint32_t size) { return KernelAlloc(size); }

    void KernelBindImportVariables(const std::vector<std::pair<uint32_t, uint32_t>>& slots,
                                   const std::vector<std::string>& libraries,
                                   const std::vector<uint32_t>& libraryOfSlot)
    {
        std::unordered_map<uint32_t, uint32_t> kernelVars;

        auto var = [&](uint32_t ordinal, uint32_t size) {
            uint32_t a = MakeVar(size);
            kernelVars[ordinal] = a;
            return a;
        };

        // XboxHardwareInfo { be32 flags; u8 number_of_processors; u8 pci_bridge_revision; u8 reserved[6]; be16 bldr_magic; be16 bldr_flags; }
        uint32_t hw = var(0x156, 0x10);
        Store32(hw, 0x00000020);
        Store8(hw + 4, 6);
        Store8(hw + 5, 0x60);
        // XboxKrnlVersion / XboxKrnlBaseVersion
        for (uint32_t ord : { 0x157u, 0x158u })
        {
            uint32_t v = var(ord, 8);
            Store16(v, 2); Store16(v + 2, 0); Store16(v + 4, 21250); Store16(v + 6, 0);
        }
        // KeTimeStampBundle { be64 interrupt_time; be64 system_time; be32 tick_count; be32 padding; }
        s_timeStampBundle = var(0xAD, 0x18);
        // ExLoadedCommandLine (char array)
        uint32_t cmd = var(0x1AE, 0x400);
        {
            // engine arguments go to devkit:\Tungsten\cmdline.txt (see main.cpp); the game appends
            // that file to this line, so adding them here as well would pass them twice
            std::string line = "\"default.xex\"";
            memcpy(Host(cmd), line.c_str(), std::min<size_t>(line.size(), 0x3FF));
        }
        uint32_t img = var(0x1AF, 0x100);
        memcpy(Host(img), "\\Device\\Cdrom0\\default.xex", 27);
        // XexExecutableModuleHandle: pointer to the LDR entry
        uint32_t modh = var(0x193, 4);
        Store32(modh, g_module.ldrEntry);
        var(0x1BE, 4);                        // VdGlobalDevice
        var(0x1BF, 4);                        // VdGlobalXamDevice
        Store32(var(0x1C0, 4), 500);          // VdGpuClockInMHz
        {
            uint32_t cs = var(0x1C1, 0x1C);   // VdHSIOCalibrationLock (RTL_CRITICAL_SECTION)
            Store8(cs, 1);
            Store32(cs + 0x10, 0xFFFFFFFF);   // lock count -1 = free
        }
        var(0x59, 0x100);                     // KeDebugMonitorData
        var(0x266, 0x100);                    // KeCertMonitorData
        Store32(var(0x0C, 4), 0xFFFFFFFF);    // ExConsoleGameRegion

        for (size_t i = 0; i < slots.size(); i++)
        {
            auto [slot, ordinal] = slots[i];
            const std::string& lib = libraryOfSlot[i] < libraries.size() ? libraries[libraryOfSlot[i]] : std::string();
            uint32_t address = 0;
            if (lib == "xboxkrnl.exe")
            {
                auto it = kernelVars.find(ordinal);
                if (it != kernelVars.end()) address = it->second;
                else
                {
                    // unknown variable (object types etc.): give it unique zeroed storage
                    address = var(ordinal, 0x100);
                    LOGI("Kernel variable ordinal %03X bound to zeroed storage", ordinal);
                }
            }
            else
            {
                address = MakeVar(0x100);
                LOGI("%s variable ordinal %u bound to zeroed storage", lib.c_str(), ordinal);
            }
            Store32(slot, address);
        }
    }

    // ---------------------------------------------------------------- clock

    uint64_t TimebaseNow()
    {
        // 50 MHz timebase = 100 ns ticks / 2
        return PlatformTicks100ns() / 2;
    }

    static void* s_clockThread = nullptr;

    void KernelStartClock()
    {
        s_clockThread = PlatformCreateThread([] {
            PlatformSetThreadName("wolf clock");
            while (!g_exitRequested)
            {
                if (s_timeStampBundle)
                {
                    uint64_t ticks = PlatformTicks100ns();
                    Store64(s_timeStampBundle + 0, ticks);
                    Store64(s_timeStampBundle + 8, PlatformSystemTimeFiletime());
                    Store32(s_timeStampBundle + 16, uint32_t(ticks / 10000));
                }
                PlatformSleepMs(1);
            }
        }, 256 * 1024);
    }
}

uint64_t PPCQueryTimebase()
{
    return wolf::TimebaseNow();
}
