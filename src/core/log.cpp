#include "log.h"

#include <mutex>
#include <chrono>
#include <filesystem>

namespace wolf
{
    LogLevel g_logLevel = LogLevel::Info;
    bool g_traceImports = false;

    static FILE* s_file = nullptr;
    static std::mutex s_mutex;
    static auto s_start = std::chrono::steady_clock::now();

    void LogInit(const std::string& path)
    {
        std::lock_guard lock(s_mutex);
        if (s_file) fclose(s_file);
#ifdef _WIN32
        s_file = _wfopen(std::filesystem::u8path(path).c_str(), L"w");
#else
        s_file = fopen(path.c_str(), "w");
#endif
    }

    void LogWrite(LogLevel level, const char* fmt, ...)
    {
        char buffer[4096];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buffer, sizeof(buffer), fmt, args);
        va_end(args);

        static const char* tags[] = { "T", "I", "W", "E" };
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count();

        std::lock_guard lock(s_mutex);
        fprintf(stdout, "[%9.3f %s] %s\n", t, tags[int(level)], buffer);
        if (s_file)
        {
            fprintf(s_file, "[%9.3f %s] %s\n", t, tags[int(level)], buffer);
            if (level >= LogLevel::Warn) fflush(s_file);
        }
    }

    void LogFlush()
    {
        std::lock_guard lock(s_mutex);
        fflush(stdout);
        if (s_file) fflush(s_file);
    }
}
