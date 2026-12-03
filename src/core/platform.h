#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <filesystem>

namespace wolf
{
    // UTF-8 conversion helpers for std::filesystem paths (C++20 returns char8_t strings)
    inline std::string ToUtf8(const std::filesystem::path& p)
    {
        auto u = p.u8string();
        return std::string(reinterpret_cast<const char*>(u.data()), u.size());
    }

    // Host thread with a large stack (recompiled functions keep guest registers in locals).
    void* PlatformCreateThread(std::function<void()> fn, size_t stackSize);
    void PlatformJoinThread(void* handle);
    void PlatformSetThreadName(const char* name);

    uint64_t PlatformTicks100ns();        // monotonic, 100 ns units
    uint64_t PlatformSystemTimeFiletime(); // 100 ns since 1601-01-01 (UTC)
    void PlatformSleepMs(uint32_t ms);
    void PlatformYield();

    std::string PlatformExecutableDir();
    std::string PlatformPickFolder(const char* title); // empty if cancelled/unsupported
    void PlatformMessageBox(const char* title, const char* text);
}
