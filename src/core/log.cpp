#include "log.h"

#include <mutex>
#include <chrono>
#include <filesystem>
#include <deque>

namespace wolf
{
    LogLevel g_logLevel = LogLevel::Info;
    bool g_traceImports = false;

    static FILE* s_file = nullptr;
    static std::mutex s_mutex;
    static auto s_start = std::chrono::steady_clock::now();
    static std::deque<LogEntry> s_recent;
    static uint64_t s_sequence = 0;
    constexpr size_t kRecentLines = 4000;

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
            // flush warnings at once and everything else at least twice a second, so a log copied
            // from a running or killed process is complete
            static double lastFlush = 0;
            if (level >= LogLevel::Warn || t - lastFlush > 0.5) { fflush(s_file); lastFlush = t; }
        }
        LogEntry e;
        e.sequence = ++s_sequence;
        e.time = t;
        e.level = level;
        e.text = buffer;
        s_recent.push_back(std::move(e));
        if (s_recent.size() > kRecentLines) s_recent.pop_front();
    }

    void LogGameConsole(const char* data, size_t length)
    {
        static std::mutex lock;
        static std::string pending, last;
        static uint32_t repeats = 0;
        std::lock_guard guard(lock);
        for (size_t i = 0; i < length; i++)
        {
            char c = data[i];
            if (c == '\r') continue;
            if (c != '\n') { if (pending.size() < 2000) pending += c; continue; }
            // strip id Tech colour codes (^1, ^7 ...)
            std::string line;
            for (size_t j = 0; j < pending.size(); j++)
            {
                if (pending[j] == '^' && j + 1 < pending.size() && pending[j + 1] >= '0' && pending[j + 1] <= '9') { j++; continue; }
                line += pending[j];
            }
            pending.clear();
            if (line == last) { repeats++; continue; }
            if (repeats) LogWrite(LogLevel::Info, "%s(letzte Zeile %u-mal wiederholt)", kGameConsolePrefix, repeats);
            repeats = 0;
            last = line;
            bool warning = line.find("WARNING") != std::string::npos || line.find("Warning") != std::string::npos;
            bool error = line.find("ERROR") != std::string::npos || line.find("Error") != std::string::npos;
            LogWrite(error ? LogLevel::Error : warning ? LogLevel::Warn : LogLevel::Info, "%s%s", kGameConsolePrefix, line.c_str());
        }
    }

    uint64_t LogCopySince(uint64_t afterSequence, std::vector<LogEntry>& out)
    {
        std::lock_guard lock(s_mutex);
        for (auto it = s_recent.rbegin(); it != s_recent.rend(); ++it)
        {
            if (it->sequence <= afterSequence)
            {
                out.insert(out.end(), it.base(), s_recent.end());
                return s_sequence;
            }
        }
        out.insert(out.end(), s_recent.begin(), s_recent.end());
        return s_sequence;
    }

    void LogFlush()
    {
        std::lock_guard lock(s_mutex);
        fflush(stdout);
        if (s_file) fflush(s_file);
    }
}
