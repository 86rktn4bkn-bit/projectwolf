// Window + status display. On Windows a real window is created (keyboard input, status text);
// elsewhere the renderer runs headless. Draw translation to D3D12 is not part of this file yet.
#include "renderer.h"
#include "gpu.h"
#include "../core/log.h"
#include "../input/input.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <chrono>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace wolf
{
    static std::atomic<uint64_t> s_shaderLoads{ 0 };
    static std::atomic<uint32_t> s_lastWidth{ 1280 }, s_lastHeight{ 720 };
    static bool s_headless = true;

#ifdef _WIN32
    static HWND s_window = nullptr;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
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
            BYTE state[256];
            GetKeyboardState(state);
            WCHAR ch[4] = {};
            int n = ToUnicode(UINT(wp), (lp >> 16) & 0xFF, state, ch, 4, 0);
            InputOnKey(uint16_t(wp), n == 1 ? uint16_t(ch[0]) : 0, true, (lp >> 30) & 1);
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;
            return 0;
        }
        case WM_KEYUP: case WM_SYSKEYUP:
            InputOnKey(uint16_t(wp), 0, false, false);
            return 0;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(200, 200, 200));
            char text[512];
            snprintf(text, sizeof(text),
                     "projectwolf - Wolfenstein (Feb 23 2013 Prototyp)\n\n"
                     "Frames: %llu   Draws: %llu   VBlanks: %llu   Shader-Uploads: %llu\n\n"
                     "Die Spiellogik laeuft. Die 3D-Ausgabe (D3D12) ist noch nicht eingebaut.\n"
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
        s_window = CreateWindowExW(0, L"projectwolf", L"Wolfenstein (Feb 23 2013) - projectwolf", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                   CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        return s_window != nullptr;
#else
        return true;
#endif
    }

    void RendererShutdown()
    {
#ifdef _WIN32
        if (s_window) DestroyWindow(s_window);
#endif
    }

    void RendererOnRegisterWrite(uint32_t, uint32_t) {}

    void RendererLoadShader(uint32_t, uint32_t, uint32_t, const uint32_t*)
    {
        s_shaderLoads++;
    }

    void RendererDraw(uint32_t, const uint32_t*, uint32_t) {}

    void RendererPresent(uint32_t, uint32_t width, uint32_t height)
    {
        if (width) s_lastWidth = width;
        if (height) s_lastHeight = height;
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
        if (s_window && now - lastRepaint > std::chrono::milliseconds(500))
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
