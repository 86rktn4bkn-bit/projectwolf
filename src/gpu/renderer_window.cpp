// Window + renderer front end. On Windows a real window is created (keyboard input) and the
// D3D12 backend draws into it; if D3D12 is unavailable a GDI status text is shown instead.
// Elsewhere the renderer runs headless.
#include "renderer.h"
#include "gpu.h"
#include "../core/log.h"
#include "../core/platform.h"
#include "soft_renderer.h"
#include "../input/input.h"

#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>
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
#elif defined(WOLF_D3D12_CHECK)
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
#ifdef WOLF_D3D12_CHECK
        // Linux: run the real D3D12 renderer against the validating stand-in (WOLF_D3D12CHECK=1)
        if (getenv("WOLF_D3D12CHECK") && !g_disableD3D12)
        {
            std::string cache = g_rendererCacheDir.empty() ? std::string("shadercache") : g_rendererCacheDir;
            d3d12::Init(nullptr, cache);
        }
#endif
        return true;
#endif
    }

    void RendererShutdown()
    {
#if defined(_WIN32) || defined(WOLF_D3D12_CHECK)
        d3d12::Shutdown();
#endif
#ifdef _WIN32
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

    // Frame capture for debugging without a GPU (WOLF_FRAMEDUMP=<seconds>): the first frame after
    // the given time is written to <exe>/framedump/frame.txt with every draw, resolve, render
    // target, texture fetch and the translated shaders (vs_/ps_<hash>.hlsl). Local only: the
    // shaders come from the game.
    namespace framedump
    {
        static const double armAt = getenv("WOLF_FRAMEDUMP") ? atof(getenv("WOLF_FRAMEDUMP")) : -1.0;
        static std::mutex lock;
        static std::unordered_map<uint64_t, std::pair<uint32_t, std::vector<uint32_t>>> shaders;   // hash -> (type, words)
        static uint64_t activeVs = 0, activePs = 0;
        static int state = 0;          // 0 waiting, 1 capturing, 2 done
        static std::string text;
        static std::set<uint64_t> used;
        static std::vector<uint32_t> resolvedThisFrame;
        static uint32_t drawIndex = 0;
        static auto start = std::chrono::steady_clock::now();

        static float F(uint32_t r) { uint32_t v = GpuReadRegister(r); float f; memcpy(&f, &v, 4); return f; }
        static uint32_t R(uint32_t r) { return GpuReadRegister(r); }

        static void Add(const char* fmt, ...)
        {
            char buf[1024];
            va_list a;
            va_start(a, fmt);
            vsnprintf(buf, sizeof(buf), fmt, a);
            va_end(a);
            text += buf;
        }

        static void OnShader(uint32_t type, const uint32_t* words, uint32_t n)
        {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < n; i++) { h ^= words[i]; h *= 1099511628211ull; }
            h ^= type;
            std::lock_guard g(lock);
            (type == 0 ? activeVs : activePs) = h;
            if (!shaders.count(h)) shaders[h] = { type, std::vector<uint32_t>(words, words + n) };
        }

        static void DescribeTextures(uint64_t sh)
        {
            auto it = shaders.find(sh);
            if (it == shaders.end()) return;
            auto r = xenos::Translate(it->second.first == 0 ? xenos::ShaderStage::Vertex : xenos::ShaderStage::Pixel,
                                      it->second.second.data(), uint32_t(it->second.second.size()));
            for (auto& tf : r.textures)
            {
                uint32_t f[6];
                for (int i = 0; i < 6; i++) f[i] = R(xenos::SHADER_CONSTANT_FETCH_00_0 + tf.slot * 6 + i);
                auto t = xenos::ParseTextureFetch(f);
                bool resolved = false;
                for (uint32_t a : resolvedThisFrame) if (a == (t.baseAddress & 0x1FFFFFFF)) resolved = true;
                Add("      %s tex slot %u dim %u: %s base %08X %ux%u fmt %u%s pitch %u swz %03X clamp %u/%u filter %u/%u%s\n",
                    it->second.first == 0 ? "VS" : "PS", tf.slot, tf.dimension, t.valid ? "" : "INVALID", t.baseAddress, t.width, t.height,
                    t.format, t.tiled ? " tiled" : "", t.pitch, t.swizzle, t.clampX, t.clampY, t.magFilter, t.minFilter,
                    resolved ? "  <- resolved this frame" : "");
            }
            if (r.vertexFetches.size())
            {
                Add("      VS fetches:");
                for (auto& vf : r.vertexFetches) Add(" [slot %u fmt %u stride %u off %d]", vf.fetchSlot, vf.format, vf.stride, vf.offset);
                Add("\n");
            }
            if (it->second.first == 1) Add("      PS writes color mask %X%s%s\n", r.colorTargetMask, r.writesDepth ? " depth" : "", r.usesKill ? " kill" : "");
            else Add("      VS exports interpolators %04X\n", r.interpolatorMask);
        }

        static void OnDraw(uint32_t opcode, const uint32_t* d, uint32_t count)
        {
            std::lock_guard g(lock);
            if (state != 1) return;
            uint32_t initiator = opcode == 0x22 ? (count > 1 ? d[1] : 0) : d[0];
            uint32_t mode = R(xenos::RB_MODECONTROL) & 7;
            uint32_t surf = R(xenos::RB_SURFACE_INFO), ci = R(xenos::RB_COLOR_INFO), di = R(xenos::RB_DEPTH_INFO);
            if (mode == 6)
            {
                uint32_t cc = R(xenos::RB_COPY_CONTROL);
                uint32_t src = cc & 7;
                uint32_t srcInfo = src == 4 ? di : R(src == 0 ? xenos::RB_COLOR_INFO : xenos::RB_COLOR1_INFO + src - 1);
                uint32_t dest = R(xenos::RB_COPY_DEST_BASE), pitch = R(xenos::RB_COPY_DEST_PITCH), info = R(xenos::RB_COPY_DEST_INFO);
                Add("#%u RESOLVE src %u (edram base %u fmt %u) surface pitch %u msaa %u -> dest %08X %ux%u destinfo %08X (fmt %u endian %u) cmd %u%s%s clear %08X/%08X\n",
                    drawIndex++, src, srcInfo & 0xFFF, (srcInfo >> 16) & 15, surf & 0x3FFF, (surf >> 16) & 3, dest,
                    pitch & 0x3FFF, (pitch >> 16) & 0x3FFF, info, (info >> 7) & 0x3F, info & 7, (cc >> 20) & 3,
                    (cc & 0x100) ? " +clearcolor" : "", (cc & 0x200) ? " +cleardepth" : "", R(xenos::RB_COLOR_CLEAR), R(xenos::RB_DEPTH_CLEAR));
                Add("      window offset %08X scissor %08X-%08X vport scale %.1f %.1f off %.1f %.1f\n", R(xenos::PA_SC_WINDOW_OFFSET),
                    R(xenos::PA_SC_WINDOW_SCISSOR_TL), R(xenos::PA_SC_WINDOW_SCISSOR_BR), F(xenos::PA_CL_VPORT_XSCALE), F(xenos::PA_CL_VPORT_YSCALE),
                    F(xenos::PA_CL_VPORT_XOFFSET), F(xenos::PA_CL_VPORT_YOFFSET));
                resolvedThisFrame.push_back(dest & 0x1FFFFFFF);
                return;
            }
            uint32_t prim = initiator & 0x3F;
            Add("#%u DRAW mode %u prim %u src %u n %u  VS %016llX PS %016llX\n", drawIndex++, mode, prim, (initiator >> 6) & 3, initiator >> 16,
                (unsigned long long)activeVs, (unsigned long long)activePs);
            Add("      surface pitch %u msaa %u | color0 base %u fmt %u | depth base %u fmt %u | c1 %08X c2 %08X c3 %08X\n",
                surf & 0x3FFF, (surf >> 16) & 3, ci & 0xFFF, (ci >> 16) & 15, di & 0xFFF, (di >> 16) & 1,
                R(xenos::RB_COLOR1_INFO), R(xenos::RB_COLOR2_INFO), R(xenos::RB_COLOR3_INFO));
            Add("      depthctl %08X blend0 %08X colorctl %08X mask %08X sc_mode %08X vte %08X clip %08X\n",
                R(xenos::RB_DEPTHCONTROL), R(xenos::RB_BLENDCONTROL0), R(xenos::RB_COLORCONTROL), R(xenos::RB_COLOR_MASK),
                R(xenos::PA_SU_SC_MODE_CNTL), R(xenos::PA_CL_VTE_CNTL), R(xenos::PA_CL_CLIP_CNTL));
            Add("      vport scale %.2f %.2f %.4f off %.2f %.2f %.4f window offset %08X scissor %08X-%08X\n",
                F(xenos::PA_CL_VPORT_XSCALE), F(xenos::PA_CL_VPORT_YSCALE), F(xenos::PA_CL_VPORT_ZSCALE),
                F(xenos::PA_CL_VPORT_XOFFSET), F(xenos::PA_CL_VPORT_YOFFSET), F(xenos::PA_CL_VPORT_ZOFFSET),
                R(xenos::PA_SC_WINDOW_OFFSET), R(xenos::PA_SC_WINDOW_SCISSOR_TL), R(xenos::PA_SC_WINDOW_SCISSOR_BR));
            uint32_t pc = R(xenos::SQ_PROGRAM_CNTL), misc = R(xenos::SQ_CONTEXT_MISC);
            Add("      program_cntl %08X (vs regs %u, ps regs %u, vs exports %u, param_gen %u) context_misc %08X (param_gen_pos %u)\n",
                pc, pc & 0x3F, (pc >> 8) & 0x3F, (pc >> 20) & 0xF, (pc >> 18) & 1, misc, (misc >> 8) & 0xFF);
            used.insert(activeVs);
            used.insert(activePs);
            DescribeTextures(activeVs);
            DescribeTextures(activePs);
            Add("      ps c0 %.3f %.3f %.3f %.3f | c1 %.3f %.3f %.3f %.3f\n",
                F(xenos::SHADER_CONSTANT_000_X + 1024), F(xenos::SHADER_CONSTANT_000_X + 1025), F(xenos::SHADER_CONSTANT_000_X + 1026),
                F(xenos::SHADER_CONSTANT_000_X + 1027), F(xenos::SHADER_CONSTANT_000_X + 1028), F(xenos::SHADER_CONSTANT_000_X + 1029),
                F(xenos::SHADER_CONSTANT_000_X + 1030), F(xenos::SHADER_CONSTANT_000_X + 1031));
        }

        static void OnPresent()
        {
            std::lock_guard g(lock);
            if (state == 0 && armAt >= 0)
            {
                double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                if (t >= armAt)
                {
                    state = 1;
                    text = "projectwolf frame dump\n";
                    LOGI("Frame dump: capturing the next frame");
                }
                return;
            }
            if (state != 1) return;
            state = 2;
            namespace fs = std::filesystem;
            fs::path dir = fs::u8path(PlatformExecutableDir()) / "framedump";
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (FILE* f = fopen(ToUtf8(dir / "frame.txt").c_str(), "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
            for (uint64_t h : used)
            {
                auto it = shaders.find(h);
                if (it == shaders.end()) continue;
                auto r = xenos::Translate(it->second.first == 0 ? xenos::ShaderStage::Vertex : xenos::ShaderStage::Pixel,
                                          it->second.second.data(), uint32_t(it->second.second.size()));
                char name[64];
                snprintf(name, sizeof(name), "%s_%016llX.hlsl", it->second.first == 0 ? "vs" : "ps", (unsigned long long)h);
                if (FILE* f = fopen(ToUtf8(dir / name).c_str(), "wb")) { fwrite(r.hlsl.data(), 1, r.hlsl.size(), f); fclose(f); }
                snprintf(name, sizeof(name), "%s_%016llX.bin", it->second.first == 0 ? "vs" : "ps", (unsigned long long)h);
                if (FILE* f = fopen(ToUtf8(dir / name).c_str(), "wb"))
                {
                    for (uint32_t w : it->second.second) { uint32_t be = __builtin_bswap32(w); fwrite(&be, 4, 1, f); }
                    fclose(f);
                }
            }
            LOGI("Frame dump: %u draws written to %s", drawIndex, ToUtf8(dir).c_str());
        }
    }

    bool g_dumpShaders = false;
    std::string g_shaderDumpDir;

    void RendererLoadShader(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate)
    {
        s_shaderLoads++;
#if defined(_WIN32) || defined(WOLF_D3D12_CHECK)
        d3d12::LoadShaderD3D(type, address, sizeDwords, immediate);
#endif
        if ((census::enabled || framedump::armAt >= 0 || soft::Enabled()) && sizeDwords && sizeDwords <= 0x4000)
        {
            std::vector<uint32_t> w(sizeDwords);
            for (uint32_t i = 0; i < sizeDwords; i++) w[i] = immediate ? immediate[i] : Load32(address + i * 4);
            if (census::enabled) census::OnShader(type, w.data(), sizeDwords);
            if (framedump::armAt >= 0) framedump::OnShader(type, w.data(), sizeDwords);
            if (soft::Enabled()) soft::OnShader(type, w.data(), sizeDwords);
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

    // WOLF_LOG_RESOLVES=1: every new resolve destination (address, size, format) once.
    static void LogResolve()
    {
        static const bool enabled = getenv("WOLF_LOG_RESOLVES") != nullptr;
        if (!enabled || (GpuReadRegister(xenos::RB_MODECONTROL) & 7) != 6) return;
        static std::mutex lock;
        static std::set<uint64_t> seen;
        uint32_t dest = GpuReadRegister(xenos::RB_COPY_DEST_BASE), pitch = GpuReadRegister(xenos::RB_COPY_DEST_PITCH);
        uint32_t info = GpuReadRegister(xenos::RB_COPY_DEST_INFO), cc = GpuReadRegister(xenos::RB_COPY_CONTROL);
        uint64_t key = (uint64_t(dest) << 32) ^ pitch ^ (uint64_t(info) << 7) ^ cc;
        std::lock_guard g(lock);
        if (!seen.insert(key).second) return;
        LOGI("Resolve: src %u -> %08X %ux%u destinfo %08X (fmt %u) control %08X", cc & 7, dest, pitch & 0x3FFF, (pitch >> 16) & 0x3FFF,
             info, (info >> 7) & 0x3F, cc);
    }

    void RendererDraw(uint32_t opcode, const uint32_t* packet, uint32_t count)
    {
        LogResolve();
        if (census::enabled) census::OnDraw();
        if (framedump::armAt >= 0) framedump::OnDraw(opcode, packet, count);
        if (soft::Enabled()) soft::OnDraw(opcode, packet, count);
#if defined(_WIN32) || defined(WOLF_D3D12_CHECK)
        d3d12::DrawD3D(opcode, packet, count);
#else
        (void)opcode; (void)packet; (void)count;
#endif
    }

    void RendererPresent(uint32_t frontbuffer, uint32_t width, uint32_t height)
    {
        if (width) s_lastWidth = width;
        if (height) s_lastHeight = height;
        if (framedump::armAt >= 0) framedump::OnPresent();
        if (soft::Enabled()) soft::OnPresent(frontbuffer);
#if defined(_WIN32) || defined(WOLF_D3D12_CHECK)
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
