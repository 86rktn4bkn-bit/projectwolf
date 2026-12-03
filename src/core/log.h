#pragma once

#include <cstdio>
#include <cstdarg>
#include <string>

namespace wolf
{
    enum class LogLevel { Trace, Info, Warn, Error };

    void LogInit(const std::string& path);
    void LogWrite(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void LogFlush();
    extern LogLevel g_logLevel;
    extern bool g_traceImports;
}

#define LOGT(...) do { if (::wolf::g_logLevel <= ::wolf::LogLevel::Trace) ::wolf::LogWrite(::wolf::LogLevel::Trace, __VA_ARGS__); } while (0)
#define LOGI(...) ::wolf::LogWrite(::wolf::LogLevel::Info, __VA_ARGS__)
#define LOGW(...) ::wolf::LogWrite(::wolf::LogLevel::Warn, __VA_ARGS__)
#define LOGE(...) ::wolf::LogWrite(::wolf::LogLevel::Error, __VA_ARGS__)
