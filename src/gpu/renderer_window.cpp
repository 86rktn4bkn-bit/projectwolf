// Window + renderer front end. On Windows a real window is created (keyboard input) and the
// D3D12 backend draws into it; if D3D12 is unavailable a GDI status text is shown instead.
// Elsewhere the renderer runs headless.
#include "renderer.h"
#include "gpu.h"
#include "../core/log.h"
#include "../input/input.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <chrono>
#include <set>
#include <vector>
#include <filesystem>
#include "../core/guest.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "renderer_d3d12.h"
#endif
#include "overlay.h"
#include "xenos_shader.h"
#include "xenos_regs.h"
#include "texture_convert.h"
#include <map>
#include <unordered_map>

namespace wolf
{
    static std::atomic<uint64_t> s_shaderLoads{ 0 };
    static std::atomic<uint32_t> s_lastWidth{ 1280 }, s_lastHeight{ 720 };
    static bool s_headless = true;
    std::string g_rendererCacheDir;   // set by main (wolfdata/shadercache)
    bool g_disableD3D12 = false;      // --no-d3d12

#ifdef _WIN32
    static HWND s_window = nullptr;

    static uint16_t KeyModifiers()
    {
        uint16_t m = 0;
        if (GetKeyState(VK_SHIFT) & 0x8000) m |= 0x08;
        if (GetKeyState(VK_CONTROL) & 0x8000) m |= 0x10;
        if (GetKeyState(VK_MENU) & 0x8000) m |= 0x20;
        return m;
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        // our own hotkeys never reach the game
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP)
        {
            bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
            bool repeat = (lp >> 30) & 1;
            if (wp == VK_F1)
            {
                if (down && !repeat && overlay::IsActive())
                {
                    overlay::Toggle();
                    InputSetBlocked(overlay::IsVisible());
                }
                return 0;
            }
            if (wp == VK_F5)
            {
                if (down && !repeat)
                {
                    std::string map = overlay::GetQuickMap();
                    LOGI("F5: devmap %s", map.c_str());
                    InputSendConsoleCommand("devmap " + map);
                }
                return 0;
            }
        }
        {
            LRESULT result = 0;
            if (overlay::HandleWindowMessage(hwnd, msg, wp, lp, result)) return result;
        }

        switch (msg)
        {
        case WM_ERASEBKGND:
            if (d3d12::IsActive()) return 1;
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            s_window = nullptr;
            PostQuitMessage(0);
            return 0;
        case WM_SETFOCUS: InputSetKeyboardFocus(true); return 0;
        case WM_KILLFOCUS: InputSetKeyboardFocus(false); return 0;
        case WM_KEYDOWN: case WM_SYSKEYDOWN:
        {
            UINT scan = (lp >> 16) & 0xFF;
            if (scan == 0x29)
            {
                // key left of "1" (^ on German, ` on US keyboards) always opens the id Tech console
                InputOnKey(0xC0, '`', true, (lp >> 30) & 1);
                return 0;
            }
            BYTE state[256];
            GetKeyboardState(state);
            WCHAR ch[4] = {};
            int n = ToUnicode(UINT(wp), scan, state, ch, 4, 4 /* do not change dead key state */);
            InputOnKey(uint16_t(wp), n == 1 ? uint16_t(ch[0]) : 0, true, (lp >> 30) & 1, KeyModifiers());
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;
            return 0;
        }
        case WM_KEYUP: case WM_SYSKEYUP:
            InputOnKey(((lp >> 16) & 0xFF) == 0x29 ? 0xC0 : uint16_t(wp), 0, false, false);
            return 0;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            if (d3d12::IsActive())
            {
                EndPaint(hwnd, &ps);
                return 0;
            }
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(200, 200, 200));
            char text[512];
            snprintf(text, sizeof(text),
                     "projectwolf - Wolfenstein (Feb 23 2013 Prototyp)\n\n"
                     "Frames: %llu   Draws: %llu   VBlanks: %llu   Shader-Uploads: %llu\n\n"
                     "Die Spiellogik laeuft, aber D3D12 konnte nicht gestartet werden (siehe Log).\n"
                     "Log: projectwolf.log neben der EXE.",
                     (unsigned long long)g_gpu.frameCount.load(), (unsigned long long)g_gpu.drawCount.load(),
                     (unsigned long long)g_gpu.vblankCount.load(), (unsigned long long)s_shaderLoads.load());
            RECT tr = rc;
            InflateRect(&tr, -20, -20);
            DrawTextA(dc, text, -1, &tr, DT_LEFT | DT_TOP);
            EndPaint(hwnd, &ps);
            return 0;
        }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
#endif

    bool RendererInit(bool headless)
    {
        s_headless = headless;
#ifdef _WIN32
        if (headless) return true;
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = L"projectwolf";
        RegisterClassExW(&wc);
        RECT r{ 0, 0, 1280, 720 };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        s_window = CreateWindowExW(0, L"projectwolf", L"Wolfenstein (Feb 23 2013) - projectwolf  |  F1 Overlay  |  ^ Konsole  |  Tab+P Dev-Menue  |  Pfeiltasten Steuerkreuz", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                   CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (!s_window) return false;
        if (!g_disableD3D12)
        {
            std::string cache = g_rendererCacheDir.empty() ? std::string("shadercache") : g_rendererCacheDir;
            d3d12::Init(s_window, cache);
        }
        return true;
#else
        return true;
#endif
    }

    void RendererShutdown()
    {
#ifdef _WIN32
        d3d12::Shutdown();
        if (s_window) DestroyWindow(s_window);
#endif
    }

    void RendererOnRegisterWrite(uint32_t, uint32_t) {}

    // Headless texture census (WOLF_TEX_CENSUS=1): which texture formats the draws really use,
    // so missing formats can be found without a GPU.
    namespace census
    {
        static const bool enabled = getenv("WOLF_TEX_CENSUS") != nullptr;
        static std::mutex lock;
        static std::unordered_map<uint64_t, std::vector<xenos::TextureFetchInfo>> shaderTextures;
        static uint64_t activeVs = 0, activePs = 0;
        static std::map<uint32_t, uint64_t> counts;   // (format << 8 | dimension << 4 | tiled) -> draws
        static auto last = std::chrono::steady_clock::now();

        static void OnShader(uint32_t type, const uint32_t* words, uint32_t n)
        {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < n; i++) { h ^= words[i]; h *= 1099511628211ull; }
            h ^= type;
            std::lock_guard g(lock);
            (type == 0 ? activeVs : activePs) = h;
            if (shaderTextures.count(h)) return;
            auto r = xenos::Translate(type == 0 ? xenos::ShaderStage::Vertex : xenos::ShaderStage::Pixel, words, n);
            shaderTextures[h] = r.textures;
        }

        static void OnDraw()
        {
            std::lock_guard g(lock);
            for (uint64_t sh : { activeVs, activePs })
            {
                auto it = shaderTextures.find(sh);
                if (it == shaderTextures.end()) continue;
                for (auto& tf : it->second)
                {
                    uint32_t f[6];
                    for (int i = 0; i < 6; i++) f[i] = GpuReadRegister(xenos::SHADER_CONSTANT_FETCH_00_0 + tf.slot * 6 + i);
                    auto info = xenos::ParseTextureFetch(f);
                    if (!info.valid) continue;
                    counts[(info.format << 8) | (tf.dimension << 4) | (info.tiled ? 1 : 0)]++;
                }
            }
            auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::seconds(10)) return;
            last = now;
            std::string line;
            for (auto& [k, n] : counts)
            {
                char buf[96];
                bool ok = xenos::HostFormatFor(k >> 8) != xenos::HostFormat::Unsupported;
                snprintf(buf, sizeof(buf), " fmt%u/dim%u%s:%llu%s", k >> 8, (k >> 4) & 15, (k & 1) ? "t" : "", (unsigned long long)n, ok ? "" : "(!)");
                line += buf;
            }
            LOGI("Texture census:%s", line.c_str());
            counts.clear();
        }
    }

    bool g_dumpShaders = false;
    std::string g_shaderDumpDir;

    void RendererLoadShader(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate)
    {
        s_shaderLoads++;
#ifdef _WIN32
        d3d12::LoadShaderD3D(type, address, sizeDwords, immediate);
#endif
        if (census::enabled && sizeDwords && sizeDwords <= 0x4000)
        {
            std::vector<uint32_t> w(sizeDwords);
            for (uint32_t i = 0; i < sizeDwords; i++) w[i] = immediate ? immediate[i] : Load32(address + i * 4);
            census::OnShader(type, w.data(), sizeDwords);
        }
        if (!g_dumpShaders || sizeDwords == 0 || sizeDwords > 0x4000) return;
        // big-endian dwords, exactly as the GPU sees them
        std::vector<uint32_t> words(sizeDwords);
        for (uint32_t i = 0; i < sizeDwords; i++)
            words[i] = immediate ? immediate[i] : Load32(address + i * 4);
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t w : words) { hash ^= w; hash *= 1099511628211ull; }
        static std::mutex lock;
        static std::set<uint64_t> seen;
        {
            std::lock_guard g(lock);
            if (!seen.insert(hash ^ type).second) return;
        }
        char name[64];
        snprintf(name, sizeof(name), "%s_%016llX.bin", type == 1 ? "ps" : "vs", (unsigned long long)hash);
        std::filesystem::create_directories(std::filesystem::u8path(g_shaderDumpDir));
        FILE* f = fopen((g_shaderDumpDir + "/" + name).c_str(), "wb");
        if (!f) return;
        for (uint32_t w : words) { uint32_t be = __builtin_bswap32(w); fwrite(&be, 4, 1, f); }
        fclose(f);
    }

    void RendererDraw(uint32_t opcode, const uint32_t* packet, uint32_t count)
    {
        if (census::enabled) census::OnDraw();
#ifdef _WIN32
        d3d12::DrawD3D(opcode, packet, count);
#else
        (void)opcode; (void)packet; (void)count;
#endif
    }

    void RendererPresent(uint32_t frontbuffer, uint32_t width, uint32_t height)
    {
        if (width) s_lastWidth = width;
        if (height) s_lastHeight = height;
#ifdef _WIN32
        d3d12::PresentD3D(frontbuffer);
#else
        (void)frontbuffer;
#endif
    }

    bool RendererPumpMessages()
    {
#ifdef _WIN32
        if (s_headless) return true;
        static auto lastRepaint = std::chrono::steady_clock::now();
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT) return false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        auto now = std::chrono::steady_clock::now();
        if (s_window && !d3d12::IsActive() && now - lastRepaint > std::chrono::milliseconds(500))
        {
            lastRepaint = now;
            InvalidateRect(s_window, nullptr, FALSE);
        }
        return s_window != nullptr;
#else
        return true;
#endif
    }
}
