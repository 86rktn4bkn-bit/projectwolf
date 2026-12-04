// Debug overlay with Dear ImGui, drawn by our own D3D12 renderer after the game picture.
//
// Threads: the window procedure runs on the main thread, the renderer (and therefore ImGui's
// NewFrame/Render) on the GPU thread. Both sides take s_lock around every ImGui call, so the
// Win32 backend still sees its messages on the window's own thread.
#include "overlay.h"
#include "renderer_d3d12.h"
#include "gpu.h"
#include "../core/log.h"
#include "../input/input.h"

#include <atomic>
#include <mutex>

namespace wolf
{
    extern std::string g_gameDirectory;
}

namespace wolf::overlay
{
    bool g_disabled = false;
    std::string g_iniPath;
    std::string g_quickMap = "game/wolf/c03/c03p3";
}

#if defined(_WIN32) && defined(WOLF_HAS_IMGUI)

#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx12.h>

#include <deque>
#include <set>
#include <vector>
#include <thread>
#include <fstream>
#include <filesystem>
#include <cstring>
#include <algorithm>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace wolf::overlay
{
    namespace
    {
        // Recursive: ImGui's Win32 handler calls ReleaseCapture() on mouse-up, which sends
        // WM_CAPTURECHANGED straight back into our window procedure on the same thread. With a
        // plain mutex that re-entry deadlocked the main thread (overlay click froze the game).
        std::recursive_mutex s_lock;
        std::atomic<bool> s_active{ false };
        std::atomic<bool> s_visible{ false };

        // descriptors reserved for ImGui textures in the renderer's shader visible heap
        D3D12_CPU_DESCRIPTOR_HANDLE s_cpu0{};
        D3D12_GPU_DESCRIPTOR_HANDLE s_gpu0{};
        uint32_t s_descriptorSize = 0;
        std::vector<uint32_t> s_freeDescriptors;

        // windows
        bool s_showPerformance = true, s_showMaps = true, s_showConsole = true, s_showRenderer = false, s_showLog = false;

        // map loader
        std::mutex s_mapLock;
        std::vector<std::string> s_maps;
        std::atomic<bool> s_mapsReady{ false };
        std::string s_mapScanInfo;
        char s_customMap[256] = {};
        bool s_hideAfterLoad = true;

        // log + console output
        struct Line { LogLevel level; double time; std::string text; };
        std::deque<Line> s_log;
        std::deque<std::string> s_consoleLines;
        uint64_t s_logSequence = 0;
        ImGuiTextFilter s_logFilter;
        bool s_logLevels[4] = { true, true, true, true };
        bool s_logAutoScroll = true, s_logOnlyGame = false;
        char s_consoleInput[256] = {};
        std::vector<std::string> s_history;
        int s_historyPos = -1;
        bool s_consoleScrollToBottom = true;

        // shader cache files on disk (counted on request)
        long s_cacheFiles = -1;

        void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
        {
            if (s_freeDescriptors.empty())
            {
                LOGE("Overlay: no descriptors left for ImGui textures");
                *cpu = s_cpu0;
                *gpu = s_gpu0;
                return;
            }
            uint32_t i = s_freeDescriptors.back();
            s_freeDescriptors.pop_back();
            cpu->ptr = s_cpu0.ptr + size_t(i) * s_descriptorSize;
            gpu->ptr = s_gpu0.ptr + uint64_t(i) * s_descriptorSize;
        }

        void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
        {
            s_freeDescriptors.push_back(uint32_t((cpu.ptr - s_cpu0.ptr) / s_descriptorSize));
        }

        // ---------------------------------------------------------------- map list

        bool IsPathChar(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '/' || c == '-' || c == '.';
        }

        // Maps are stored inside base\*.resources; every map has a "maps/<name>.entities" entry.
        void ScanMaps(std::string gameDir)
        {
            namespace fs = std::filesystem;
            std::set<std::string> found;
            size_t files = 0;
            std::error_code ec;
            for (auto& e : fs::directory_iterator(fs::u8path(gameDir) / "base", ec))
            {
                if (e.path().extension() != ".resources") continue;
                files++;
                std::ifstream f(e.path(), std::ios::binary);
                constexpr size_t kChunk = 8u << 20, kOverlap = 512;
                std::vector<char> buf(kChunk + kOverlap);
                size_t keep = 0;
                while (f)
                {
                    f.read(buf.data() + keep, std::streamsize(kChunk));
                    size_t got = size_t(f.gcount());
                    if (!got) break;
                    size_t n = keep + got;
                    for (size_t i = 0; i + 5 <= n;)
                    {
                        const void* p = memchr(buf.data() + i, 'm', n - i);
                        if (!p) break;
                        i = size_t(static_cast<const char*>(p) - buf.data());
                        if (i + 5 <= n && memcmp(buf.data() + i, "maps/", 5) == 0)
                        {
                            size_t j = i + 5;
                            while (j < n && IsPathChar(buf[j])) j++;
                            std::string path(buf.data() + i + 5, j - i - 5);
                            size_t ext = path.find(".entities");
                            if (ext != std::string::npos && ext > 0) found.insert(path.substr(0, ext));
                            i = j;
                        }
                        else i++;
                    }
                    keep = std::min(kOverlap, n);
                    memmove(buf.data(), buf.data() + n - keep, keep);
                }
            }
            std::lock_guard g(s_mapLock);
            s_maps.assign(found.begin(), found.end());
            char info[128];
            snprintf(info, sizeof(info), "%zu Karten in %zu .resources-Dateien", s_maps.size(), files);
            s_mapScanInfo = info;
            s_mapsReady = true;
            LOGI("Overlay: %s", info);
        }

        // ---------------------------------------------------------------- helpers

        void SendCommand(const std::string& command)
        {
            std::string cmd = command;
            while (!cmd.empty() && (cmd.back() == ' ' || cmd.back() == '\n')) cmd.pop_back();
            while (!cmd.empty() && cmd.front() == ' ') cmd.erase(cmd.begin());
            if (cmd.empty()) return;
            s_consoleLines.push_back("> " + cmd);
            if (s_history.empty() || s_history.back() != cmd) s_history.push_back(cmd);
            s_historyPos = -1;
            s_consoleScrollToBottom = true;
            LOGI("Overlay: Konsolenbefehl \"%s\"", cmd.c_str());
            InputSendConsoleCommand(cmd);
        }

        void LoadMap(const std::string& name, bool dev)
        {
            if (name.empty()) return;
            g_quickMap = name;
            SendCommand((dev ? "devmap " : "map ") + name);
            if (s_hideAfterLoad)
            {
                s_visible = false;
                InputSetBlocked(false);
            }
        }

        void PullLog()
        {
            std::vector<LogEntry> fresh;
            s_logSequence = LogCopySince(s_logSequence, fresh);
            size_t prefix = strlen(kGameConsolePrefix);
            for (auto& e : fresh)
            {
                if (e.text.compare(0, prefix, kGameConsolePrefix) == 0)
                {
                    s_consoleLines.push_back(e.text.substr(prefix));
                    s_consoleScrollToBottom = true;
                }
                s_log.push_back({ e.level, e.time, std::move(e.text) });
            }
            while (s_log.size() > 4000) s_log.pop_front();
            while (s_consoleLines.size() > 2000) s_consoleLines.pop_front();
        }

        float AverageFrameMs(const d3d12::Stats& st, int frames)
        {
            float sum = 0;
            int n = 0;
            for (int i = 1; i <= frames && i <= d3d12::Stats::kHistory; i++)
            {
                float v = st.frameMs[(st.historyPos - i + d3d12::Stats::kHistory) % d3d12::Stats::kHistory];
                if (v <= 0) continue;
                sum += v;
                n++;
            }
            return n ? sum / float(n) : 0.0f;
        }

        // ---------------------------------------------------------------- windows

        void DrawMenuBar(const d3d12::Stats* st)
        {
            if (!ImGui::BeginMainMenuBar()) return;
            if (ImGui::BeginMenu("Fenster"))
            {
                ImGui::MenuItem("Performance", nullptr, &s_showPerformance);
                ImGui::MenuItem("Map-Loader", nullptr, &s_showMaps);
                ImGui::MenuItem("Konsole", nullptr, &s_showConsole);
                ImGui::MenuItem("Renderer", nullptr, &s_showRenderer);
                ImGui::MenuItem("Log", nullptr, &s_showLog);
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Tasten"))
            {
                ImGui::TextUnformatted("F1          Overlay ein/aus (Maus + Tastatur gehen dann ans Overlay)");
                ImGui::TextUnformatted("F5          ausgewaehlte Karte laden (devmap)");
                ImGui::TextUnformatted("^           Spielkonsole (Taste links neben 1)");
                ImGui::TextUnformatted("Tab + P     Dev-Menue im Titelbild (Back halten + Start)");
                ImGui::Separator();
                ImGui::TextUnformatted("Pfeiltasten Steuerkreuz (Menues)    WASD  linker Stick");
                ImGui::TextUnformatted("I J K L     rechter Stick (Umsehen) Enter/Leertaste  A");
                ImGui::TextUnformatted("Esc  B      E  X      R  Y          Q / F  LB / RB");
                ImGui::TextUnformatted("Z / Bild-auf  LT    X / Bild-ab  RT   Shift / C  Sticks druecken");
                ImGui::EndMenu();
            }
            if (st)
            {
                float ms = AverageFrameMs(*st, 60);
                char text[96];
                snprintf(text, sizeof(text), "%.1f FPS  |  F1 schliesst das Overlay", ms > 0 ? 1000.0f / ms : 0.0f);
                ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::CalcTextSize(text).x - 16);
                ImGui::TextUnformatted(text);
            }
            ImGui::EndMainMenuBar();
        }

        void DrawPerformance(const d3d12::Stats& st)
        {
            ImGui::SetNextWindowPos(ImVec2(10, 30), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(420, 300), ImGuiCond_FirstUseEver);
            if (!ImGui::Begin("Performance", &s_showPerformance)) { ImGui::End(); return; }
            float ms = AverageFrameMs(st, 60);
            ImGui::Text("FPS: %.1f   Frametime: %.2f ms (Mittel ueber 60 Bilder)", ms > 0 ? 1000.0f / ms : 0.0f, ms);
            float values[d3d12::Stats::kHistory];
            float maxMs = 1;
            for (int i = 0; i < d3d12::Stats::kHistory; i++)
            {
                values[i] = st.frameMs[(st.historyPos + i) % d3d12::Stats::kHistory];
                maxMs = std::max(maxMs, values[i]);
            }
            char label[64];
            snprintf(label, sizeof(label), "Frametime (max %.1f ms)", maxMs);
            ImGui::PlotLines("##frametime", values, d3d12::Stats::kHistory, 0, label, 0.0f, std::max(34.0f, maxMs * 1.1f), ImVec2(-1, 90));
            if (ImGui::BeginTable("perf", 3, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg))
            {
                ImGui::TableSetupColumn("");
                ImGui::TableSetupColumn("letztes Bild");
                ImGui::TableSetupColumn("gesamt");
                ImGui::TableHeadersRow();
                auto row = [](const char* name, uint64_t last, uint64_t total) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(name);
                    ImGui::TableNextColumn(); ImGui::Text("%llu", (unsigned long long)last);
                    ImGui::TableNextColumn(); ImGui::Text("%llu", (unsigned long long)total);
                };
                row("Draws", st.lastDraws, st.totalDraws);
                row("uebersprungen", st.lastSkipped, st.totalSkipped);
                row("Resolves", st.lastResolves, st.totalResolves);
                ImGui::EndTable();
            }
            ImGui::Text("Bilder: %llu   VBlanks: %llu   GPU-Swaps: %llu", (unsigned long long)st.frame,
                        (unsigned long long)g_gpu.vblankCount.load(), (unsigned long long)g_gpu.frameCount.load());
            ImGui::Text("Upload: %.2f MB   Deskriptoren: %u", double(st.uploadBytesThisFrame) / (1024.0 * 1024.0), st.viewDescriptorsThisFrame);
            ImGui::End();
        }

        void DrawMaps()
        {
            ImGui::SetNextWindowPos(ImVec2(440, 30), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(380, 300), ImGuiCond_FirstUseEver);
            if (!ImGui::Begin("Map-Loader", &s_showMaps)) { ImGui::End(); return; }
            std::vector<std::string> maps;
            std::string info;
            {
                std::lock_guard g(s_mapLock);
                maps = s_maps;
                info = s_mapScanInfo;
            }
            if (!s_mapsReady) ImGui::TextUnformatted("Suche Karten in base\\*.resources ...");
            else ImGui::TextDisabled("%s", info.c_str());
            if (ImGui::BeginListBox("##maps", ImVec2(-1, 150)))
            {
                for (auto& m : maps)
                {
                    bool selected = m == g_quickMap;
                    if (ImGui::Selectable(m.c_str(), selected, ImGuiSelectableFlags_AllowDoubleClick))
                    {
                        g_quickMap = m;
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) LoadMap(m, true);
                    }
                }
                ImGui::EndListBox();
            }
            ImGui::Text("Auswahl: %s", g_quickMap.c_str());
            if (ImGui::Button("Laden (devmap)")) LoadMap(g_quickMap, true);
            ImGui::SameLine();
            if (ImGui::Button("Laden (map)")) LoadMap(g_quickMap, false);
            ImGui::SameLine();
            ImGui::Checkbox("danach Overlay schliessen", &s_hideAfterLoad);
            ImGui::SetNextItemWidth(-90);
            ImGui::InputTextWithHint("##custom", "eigener Pfad, z. B. game/wolf/c03/c03p3", s_customMap, sizeof(s_customMap));
            ImGui::SameLine();
            if (ImGui::Button("Laden##custom") && s_customMap[0]) LoadMap(s_customMap, true);
            ImGui::TextDisabled("F5 laedt die ausgewaehlte Karte, auch ohne Overlay.");
            ImGui::End();
        }

        int HistoryCallback(ImGuiInputTextCallbackData* data)
        {
            if (data->EventFlag != ImGuiInputTextFlags_CallbackHistory || s_history.empty()) return 0;
            int prev = s_historyPos;
            if (data->EventKey == ImGuiKey_UpArrow)
                s_historyPos = s_historyPos < 0 ? int(s_history.size()) - 1 : std::max(0, s_historyPos - 1);
            else if (data->EventKey == ImGuiKey_DownArrow && s_historyPos >= 0)
                s_historyPos = s_historyPos + 1 >= int(s_history.size()) ? -1 : s_historyPos + 1;
            if (prev != s_historyPos)
            {
                data->DeleteChars(0, data->BufTextLen);
                if (s_historyPos >= 0) data->InsertChars(0, s_history[size_t(s_historyPos)].c_str());
            }
            return 0;
        }

        void DrawConsole()
        {
            ImGui::SetNextWindowPos(ImVec2(10, 340), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(620, 320), ImGuiCond_FirstUseEver);
            if (!ImGui::Begin("Konsole", &s_showConsole)) { ImGui::End(); return; }
            ImGui::TextDisabled("Befehle gehen an die Spielkonsole (wie Taste ^). Ausgabe = qconsole.log des Spiels.");
            for (const char* quick : { "devGui 1", "devGui 2", "devGui 0", "com_showFPS 1", "con_drawWarnings 0", "listCmds" })
            {
                if (ImGui::SmallButton(quick)) SendCommand(quick);
                ImGui::SameLine();
            }
            if (ImGui::SmallButton("Ansicht leeren")) s_consoleLines.clear();
            float footer = ImGui::GetStyle().ItemSpacing.y + ImGui::GetFrameHeightWithSpacing();
            if (ImGui::BeginChild("##output", ImVec2(0, -footer), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
            {
                ImGuiListClipper clip;
                clip.Begin(int(s_consoleLines.size()));
                while (clip.Step())
                    for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++)
                    {
                        const std::string& l = s_consoleLines[size_t(i)];
                        bool cmd = l.compare(0, 2, "> ") == 0;
                        bool warn = l.find("WARNING") != std::string::npos || l.find("Warning") != std::string::npos;
                        bool err = l.find("ERROR") != std::string::npos || l.find("Error") != std::string::npos;
                        ImVec4 c = cmd ? ImVec4(0.5f, 0.8f, 1, 1) : err ? ImVec4(1, 0.4f, 0.4f, 1) : warn ? ImVec4(1, 0.85f, 0.4f, 1) : ImVec4(0.9f, 0.9f, 0.9f, 1);
                        ImGui::TextColored(c, "%s", l.c_str());
                    }
                if (s_consoleScrollToBottom) ImGui::SetScrollHereY(1.0f);
                s_consoleScrollToBottom = false;
            }
            ImGui::EndChild();
            ImGui::SetNextItemWidth(-80);
            bool enter = ImGui::InputTextWithHint("##input", "Befehl, z. B. devmap game/wolf/c03/c03p3", s_consoleInput, sizeof(s_consoleInput),
                                                  ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory, HistoryCallback);
            ImGui::SameLine();
            if (ImGui::Button("Senden") || enter)
            {
                SendCommand(s_consoleInput);
                s_consoleInput[0] = 0;
                ImGui::SetKeyboardFocusHere(-1);
            }
            ImGui::End();
        }

        void DrawRenderer(d3d12::Stats& st)
        {
            ImGui::SetNextWindowPos(ImVec2(830, 30), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(430, 460), ImGuiCond_FirstUseEver);
            if (!ImGui::Begin("Renderer", &s_showRenderer)) { ImGui::End(); return; }
            ImGui::Checkbox("Wireframe", &st.options.wireframe);
            ImGui::BeginDisabled();
            bool top = true;
            ImGui::Checkbox("Nur oberste Mip-Stufe", &top);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("(?)");
            if (ImGui::BeginItemTooltip())
            {
                ImGui::TextUnformatted("Mip-Ketten werden noch nicht hochgeladen,\ndeshalb ist das im Moment immer an.");
                ImGui::EndTooltip();
            }
            ImGui::Checkbox("Seitenverhaeltnis 16:9 beibehalten", &st.options.keepAspect);

            ImGui::SeparatorText("D3D12");
            ImGui::Text("Grafikkarte: %s", st.adapter.empty() ? "?" : st.adapter.c_str());
            ImGui::Text("VRAM: %llu MB, belegt %llu / Budget %llu MB", (unsigned long long)(st.dedicatedVram >> 20),
                        (unsigned long long)(st.vramUsage >> 20), (unsigned long long)(st.vramBudget >> 20));
            ImGui::Text("Backbuffer: %u x %u", st.backbufferWidth, st.backbufferHeight);
            ImGui::Text("Debug-Schicht: %s", st.debugLayer ? "an" : "aus (Start mit WOLF_D3D12_DEBUG=1)");
            ImGui::Text("Shader: %zu (%zu fehlgeschlagen)   Pipelines: %zu (%zu fehlgeschlagen)", st.shaders, st.shadersFailed, st.psos, st.psosFailed);
            ImGui::Text("Texturen: %zu   Render Targets: %zu   Resolve-Ziele: %zu", st.textures, st.renderTargets, st.resolvedTextures);
            ImGui::Text("Textur-Aktualisierungen: %llu", (unsigned long long)st.textureUpdates);
            ImGui::Text("Hintergrund-Jobs (Shader/Pipelines): %u", st.pendingJobs);
            ImGui::Text("CPU-Deskriptoren: %u", st.cpuViews);
            if (st.debugLayer)
            {
                ImGui::Text("Debug-Meldungen: %zu", st.debugMessages.size());
                if (ImGui::BeginChild("##dbg", ImVec2(0, 110), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
                    for (auto& m : st.debugMessages) ImGui::TextUnformatted(m.c_str());
                ImGui::EndChild();
            }

            ImGui::SeparatorText("Shader-Cache");
            ImGui::TextWrapped("Ordner: %s", st.cacheDir.c_str());
            ImGui::Text("aus dem Cache: %llu   neu kompiliert: %llu   Fehler: %llu", (unsigned long long)st.cacheHits,
                        (unsigned long long)st.compiled, (unsigned long long)st.compileFailures);
            if (ImGui::Button("Dateien zaehlen"))
            {
                s_cacheFiles = 0;
                std::error_code ec;
                for (auto& e : std::filesystem::directory_iterator(std::filesystem::u8path(st.cacheDir), ec))
                    if (e.path().extension() == ".cso") s_cacheFiles++;
            }
            if (s_cacheFiles >= 0) { ImGui::SameLine(); ImGui::Text("%ld Dateien", s_cacheFiles); }
            if (ImGui::Button("Shader-Cache auf der Festplatte leeren"))
            {
                d3d12::ClearShaderCacheOnDisk();
                s_cacheFiles = -1;
            }
            ImGui::End();
        }

        void DrawLog()
        {
            ImGui::SetNextWindowPos(ImVec2(640, 340), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(620, 320), ImGuiCond_FirstUseEver);
            if (!ImGui::Begin("Log", &s_showLog)) { ImGui::End(); return; }
            s_logFilter.Draw("Filter", 180);
            ImGui::SameLine(); ImGui::Checkbox("T", &s_logLevels[0]);
            ImGui::SameLine(); ImGui::Checkbox("I", &s_logLevels[1]);
            ImGui::SameLine(); ImGui::Checkbox("W", &s_logLevels[2]);
            ImGui::SameLine(); ImGui::Checkbox("E", &s_logLevels[3]);
            ImGui::Checkbox("nur Spielkonsole", &s_logOnlyGame);
            ImGui::SameLine(); ImGui::Checkbox("Auto-Scroll", &s_logAutoScroll);
            ImGui::SameLine();
            bool copy = ImGui::Button("Kopieren");
            ImGui::SameLine();
            if (ImGui::Button("Leeren")) s_log.clear();

            std::vector<int> shown;
            shown.reserve(s_log.size());
            size_t prefix = strlen(kGameConsolePrefix);
            for (size_t i = 0; i < s_log.size(); i++)
            {
                const Line& l = s_log[i];
                if (!s_logLevels[int(l.level)]) continue;
                if (s_logOnlyGame && l.text.compare(0, prefix, kGameConsolePrefix) != 0) continue;
                if (!s_logFilter.PassFilter(l.text.c_str())) continue;
                shown.push_back(int(i));
            }
            if (copy)
            {
                std::string all;
                for (int i : shown) { all += s_log[size_t(i)].text; all += '\n'; }
                ImGui::SetClipboardText(all.c_str());
            }
            if (ImGui::BeginChild("##log", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
            {
                static const ImVec4 colors[4] = { ImVec4(0.6f, 0.6f, 0.6f, 1), ImVec4(0.9f, 0.9f, 0.9f, 1), ImVec4(1, 0.85f, 0.4f, 1), ImVec4(1, 0.4f, 0.4f, 1) };
                static const char* tags = "TIWE";
                ImGuiListClipper clip;
                clip.Begin(int(shown.size()));
                while (clip.Step())
                    for (int r = clip.DisplayStart; r < clip.DisplayEnd; r++)
                    {
                        const Line& l = s_log[size_t(shown[size_t(r)])];
                        ImGui::TextColored(colors[int(l.level)], "[%9.3f %c] %s", l.time, tags[int(l.level)], l.text.c_str());
                    }
                if (s_logAutoScroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 20) ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndChild();
            ImGui::End();
        }
    }

    bool Init(const InitInfo& info)
    {
        if (g_disabled || s_active) return false;
        std::lock_guard g(s_lock);
        s_cpu0 = info.firstCpu;
        s_gpu0 = info.firstGpu;
        s_descriptorSize = info.descriptorSize;
        s_freeDescriptors.clear();
        for (uint32_t i = info.descriptorCount; i-- > 0;) s_freeDescriptors.push_back(i);

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = g_iniPath.empty() ? nullptr : g_iniPath.c_str();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        ImGui::StyleColorsDark();
        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowRounding = 5;
        style.FrameRounding = 3;
        style.Colors[ImGuiCol_WindowBg].w = 0.92f;

        wchar_t windir[MAX_PATH] = {};
        GetWindowsDirectoryW(windir, MAX_PATH);
        std::filesystem::path font = std::filesystem::path(windir) / L"Fonts" / L"segoeui.ttf";
        std::error_code ec;
        if (std::filesystem::exists(font, ec))
        {
            auto u8 = font.u8string();   // char8_t in C++20
            std::string path(reinterpret_cast<const char*>(u8.data()), u8.size());
            io.Fonts->AddFontFromFileTTF(path.c_str(), 17.0f);
        }

        if (!ImGui_ImplWin32_Init(info.hwnd))
        {
            ImGui::DestroyContext();
            LOGW("Overlay: Win32 backend failed");
            return false;
        }
        ImGui_ImplDX12_InitInfo ii;
        ii.Device = info.device;
        ii.CommandQueue = info.queue;
        ii.NumFramesInFlight = info.framesInFlight;
        ii.RTVFormat = info.rtvFormat;
        ii.DSVFormat = DXGI_FORMAT_UNKNOWN;
        ii.SrvDescriptorHeap = info.heap;
        ii.SrvDescriptorAllocFn = SrvAlloc;
        ii.SrvDescriptorFreeFn = SrvFree;
        if (!ImGui_ImplDX12_Init(&ii))
        {
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
            LOGW("Overlay: DX12 backend failed");
            return false;
        }
        s_active = true;
        std::thread(ScanMaps, g_gameDirectory).detach();
        LOGI("Overlay ready (F1)");
        return true;
    }

    void Shutdown()
    {
        if (!s_active) return;
        std::lock_guard g(s_lock);
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        s_active = false;
        s_visible = false;
    }

    bool IsActive() { return s_active; }
    bool IsVisible() { return s_active && s_visible; }

    std::string GetQuickMap()
    {
        std::lock_guard g(s_lock);
        return g_quickMap;
    }

    void SetVisible(bool visible)
    {
        if (!s_active) return;
        std::lock_guard g(s_lock);
        if (!visible && s_visible) ImGui::GetIO().ClearInputKeys();
        s_visible = visible;
    }

    void Toggle() { SetVisible(!s_visible); }

    bool HandleWindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result)
    {
        if (!s_active || !s_visible) return false;
        bool input = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
        if ((msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && wp == VK_F4) return false;   // Alt+F4 still closes
        LRESULT r;
        {
            std::lock_guard g(s_lock);
            r = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        }
        if (msg == WM_SETCURSOR && r) { result = TRUE; return true; }
        if (input) { result = 0; return true; }
        return false;
    }

    void Render(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t width, uint32_t height)
    {
        if (!s_active || !s_visible) return;
        std::lock_guard g(s_lock);
        PullLog();
        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::GetIO().DisplaySize = ImVec2(float(width), float(height));
        ImGui::NewFrame();

        d3d12::Stats* st = d3d12::GetStats();
        DrawMenuBar(st);
        if (st && s_showPerformance) DrawPerformance(*st);
        if (s_showMaps) DrawMaps();
        if (s_showConsole) DrawConsole();
        if (st && s_showRenderer) DrawRenderer(*st);
        if (s_showLog) DrawLog();

        ImGui::Render();
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
    }
}

#else   // no overlay on this platform / build

namespace wolf::overlay
{
#ifdef _WIN32
    bool Init(const InitInfo&) { return false; }
    void Shutdown() {}
    bool HandleWindowMessage(HWND, UINT, WPARAM, LPARAM, LRESULT&) { return false; }
    void Render(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, uint32_t, uint32_t) {}
#endif
    std::string GetQuickMap() { return g_quickMap; }
    bool IsActive() { return false; }
    bool IsVisible() { return false; }
    void SetVisible(bool) {}
    void Toggle() {}
}

#endif
