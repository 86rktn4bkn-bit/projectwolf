// projectwolf - native PC port of the Wolfenstein (Feb 23 2013, Xbox 360) prototype.
//
// Usage: projectwolf [--game <folder with Tungsten.xex>] [--data <folder>] [--headless]
//                    [--trace] [--args "<extra engine command line>"]
#include "core/log.h"
#include "core/memory.h"
#include "core/platform.h"
#include "kernel/kernel.h"
#include "gpu/renderer.h"
#include "gpu/overlay.h"
#include "input/input.h"

#include <filesystem>

#ifdef _WIN32
// D3D12 Agility SDK: if a D3D12 folder next to the EXE holds D3D12Core.dll and d3d12SDKLayers.dll
// (from the Microsoft.Direct3D.D3D12 NuGet package, version WOLF_D3D12_SDK_VERSION), Windows loads
// that runtime and its debug layer (WOLF_D3D12_DEBUG=1) works without the optional "Graphics Tools".
// Without the folder the system runtime is used as before.
#ifndef WOLF_D3D12_SDK_VERSION
#define WOLF_D3D12_SDK_VERSION 0
#endif
#if WOLF_D3D12_SDK_VERSION
extern "C"
{
    __declspec(dllexport) extern const unsigned int D3D12SDKVersion = WOLF_D3D12_SDK_VERSION;
    __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}
#endif
#endif
#include <fstream>
#include <thread>
#include <cstdlib>

namespace fs = std::filesystem;

namespace wolf
{
    std::string g_commandLineExtra;
    std::string g_gameDirectory;
    extern bool g_dumpShaders;
    extern std::string g_shaderDumpDir;
    extern std::string g_rendererCacheDir;
    extern bool g_disableD3D12;
    bool LoadExecutable(const std::string& path);
    void CrashHandlerInstall();
    void KernelStartClock();
}

using namespace wolf;

static std::string ReadIni(const fs::path& ini, const std::string& key)
{
    std::ifstream f(ini);
    std::string line;
    while (std::getline(f, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    }
    return {};
}

static void WriteIni(const fs::path& ini, const std::string& key, const std::string& value)
{
    std::vector<std::string> lines;
    {
        std::ifstream f(ini);
        std::string line;
        while (std::getline(f, line))
            if (line.rfind(key + "=", 0) != 0) lines.push_back(line);
    }
    lines.push_back(key + "=" + value);
    std::ofstream f(ini, std::ios::trunc);
    for (auto& l : lines) f << l << "\n";
}

static bool IsGameFolder(const std::string& dir)
{
    std::error_code ec;
    return !dir.empty() && fs::exists(fs::u8path(dir) / "Tungsten.xex", ec);
}

int main(int argc, char** argv)
{
    std::string exeDir = PlatformExecutableDir();
    fs::path ini = fs::u8path(exeDir) / "projectwolf.ini";
    std::string gameDir, dataDir;
    bool headless = false;

    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        if (a == "--game" && i + 1 < argc) gameDir = argv[++i];
        else if (a == "--data" && i + 1 < argc) dataDir = argv[++i];
        else if (a == "--headless") headless = true;
        else if (a == "--trace") g_logLevel = LogLevel::Trace;
        else if (a == "--dump-shaders") g_dumpShaders = true;
        else if (a == "--no-d3d12") g_disableD3D12 = true;
        else if (a == "--no-overlay") overlay::g_disabled = true;
        else if (a == "--args" && i + 1 < argc) g_commandLineExtra = argv[++i];
    }

    LogInit(ToUtf8(fs::u8path(exeDir) / "projectwolf.log"));
    LOGI("projectwolf starting (%s)", exeDir.c_str());
    CrashHandlerInstall();
    LOGI("Open file limit: %d", PlatformRaiseOpenFileLimit());

    if (gameDir.empty()) gameDir = ReadIni(ini, "game_folder");
    if (g_commandLineExtra.empty()) g_commandLineExtra = ReadIni(ini, "engine_args");
    // the developer console needs a keyboard and com_allowConsole
    g_commandLineExtra = "+com_allowConsole 1 +logFile 2" + (g_commandLineExtra.empty() ? std::string() : " " + g_commandLineExtra);
    if (!IsGameFolder(gameDir))
    {
        PlatformMessageBox("projectwolf", "Bitte waehle im naechsten Fenster den Ordner aus, in dem Tungsten.xex liegt.");
        gameDir = PlatformPickFolder("Ordner mit Tungsten.xex auswaehlen");
        if (!IsGameFolder(gameDir))
        {
            LOGE("No folder containing Tungsten.xex was selected (use --game <folder>)");
            PlatformMessageBox("projectwolf", "Im gewaehlten Ordner wurde keine Tungsten.xex gefunden.");
            return 1;
        }
        WriteIni(ini, "game_folder", gameDir);
    }
    if (dataDir.empty()) dataDir = ToUtf8(fs::u8path(exeDir) / "wolfdata");

    g_shaderDumpDir = ToUtf8(fs::u8path(dataDir) / "shaders");
    g_rendererCacheDir = ToUtf8(fs::u8path(dataDir) / "shadercache");
    g_gameDirectory = gameDir;
    overlay::g_iniPath = ToUtf8(fs::u8path(dataDir) / "imgui.ini");
    if (!MemoryInit()) return 1;
    InputInit();
    FileSystemInit(gameDir, dataDir);
    {
        // The devkit build reads its command line from devkit:\Tungsten\cmdline.txt
        std::error_code ec;
        fs::path cmdDir = fs::u8path(dataDir) / "hdd" / "Tungsten";
        fs::create_directories(cmdDir, ec);
        std::ofstream cmd(cmdDir / "cmdline.txt", std::ios::trunc);
        cmd << g_commandLineExtra;
        if (!g_commandLineExtra.empty()) LOGI("Engine command line: %s", g_commandLineExtra.c_str());
    }
    if (!LoadExecutable(ToUtf8(fs::u8path(gameDir) / "Tungsten.xex")))
    {
        PlatformMessageBox("projectwolf", "Tungsten.xex konnte nicht geladen werden. Details in projectwolf.log.");
        return 1;
    }
    KernelStartClock();
    if (!RendererInit(headless)) LOGW("Window could not be created, running headless");
    GpuInit();

    LOGI("Starting title at %08X", g_module.entryPoint);
    ThreadsSetMainEntry(g_module.entryPoint, std::max<uint32_t>(g_module.defaultStackSize, 0x100000));

    // Test hook: WOLF_AUTOCMD="<seconds>:<console command>" types the command into the game
    // console after the given time (used to test the console path without a keyboard).
    std::string autoCmd;
    double autoCmdAt = 0;
    if (const char* ac = getenv("WOLF_AUTOCMD"))
    {
        std::string v = ac;
        size_t colon = v.find(':');
        if (colon != std::string::npos) { autoCmdAt = atof(v.substr(0, colon).c_str()); autoCmd = v.substr(colon + 1); }
    }
    auto started = std::chrono::steady_clock::now();
    while (!g_exitRequested)
    {
        if (!RendererPumpMessages())
        {
            LOGI("Window closed");
            break;
        }
        if (!autoCmd.empty() && std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() >= autoCmdAt)
        {
            LOGI("WOLF_AUTOCMD: %s", autoCmd.c_str());
            InputSendConsoleCommand(autoCmd);
            autoCmd.clear();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    LOGI("Shutting down");
    LogFlush();
    ThreadsRequestExit(0);
    GpuShutdown();
    AudioShutdown();
    RendererShutdown();
    LogFlush();
    // Guest threads cannot be unwound cleanly from the outside; end the process.
    std::_Exit(0);
}
