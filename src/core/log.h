#pragma once

#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <cstdint>

namespace wolf
{
    enum class LogLevel { Trace, Info, Warn, Error };

    void LogInit(const std::string& path);
    void LogWrite(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void LogFlush();
    extern LogLevel g_logLevel;
    extern bool g_traceImports;

    // The most recent log lines are kept in memory for the debug overlay.
    struct LogEntry
    {
        uint64_t sequence = 0;
        double time = 0;
        LogLevel level = LogLevel::Info;
        std::string text;
    };
    // Appends every entry newer than `afterSequence` to `out`; returns the newest sequence number.
    uint64_t LogCopySince(uint64_t afterSequence, std::vector<LogEntry>& out);

    // Text the game writes to its console log (qconsole.log): split into lines, repeated lines
    // are collapsed, and every line is logged with the prefix "[Spiel] ".
    void LogGameConsole(const char* data, size_t length);
    constexpr const char* kGameConsolePrefix = "[Spiel] ";
}

#define LOGT(...) do { if (::wolf::g_logLevel <= ::wolf::LogLevel::Trace) ::wolf::LogWrite(::wolf::LogLevel::Trace, __VA_ARGS__); } while (0)
#define LOGI(...) ::wolf::LogWrite(::wolf::LogLevel::Info, __VA_ARGS__)
#define LOGW(...) ::wolf::LogWrite(::wolf::LogLevel::Warn, __VA_ARGS__)
#define LOGE(...) ::wolf::LogWrite(::wolf::LogLevel::Error, __VA_ARGS__)
