// Debug overlay (Dear ImGui) drawn by the D3D12 renderer on top of the game picture.
// F1 shows/hides it; while it is visible, mouse and keyboard belong to the overlay.
// Windows only; on other platforms (and with --no-overlay / --no-d3d12) every function is a no-op.
#pragma once

#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#endif

namespace wolf::overlay
{
    extern bool g_disabled;             // --no-overlay
    extern std::string g_iniPath;       // window layout (wolfdata/imgui.ini)
    extern std::string g_quickMap;      // map loaded by F5 and the map loader

#ifdef _WIN32
    struct InitInfo
    {
        HWND hwnd = nullptr;
        ID3D12Device* device = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;          // shader visible CBV/SRV/UAV heap
        D3D12_CPU_DESCRIPTOR_HANDLE firstCpu{};        // descriptors reserved for the overlay
        D3D12_GPU_DESCRIPTOR_HANDLE firstGpu{};
        uint32_t descriptorSize = 0, descriptorCount = 0;
        int framesInFlight = 2;
        DXGI_FORMAT rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    };

    bool Init(const InitInfo& info);   // main thread, before the game starts
    void Shutdown();

    // Main thread (window procedure). Returns true when the overlay consumed the message.
    bool HandleWindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result);

    // GPU thread, inside the present: draws into the bound back buffer.
    void Render(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t width, uint32_t height);
#endif

    std::string GetQuickMap();         // thread safe copy of g_quickMap (F5 on the main thread)

    bool IsActive();                   // initialised (D3D12 running and overlay not disabled)
    bool IsVisible();
    void SetVisible(bool visible);
    void Toggle();
}
