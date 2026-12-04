// Direct3D 12 backend (Windows only). Called from the renderer front end in renderer_window.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wolf::d3d12
{
    // Switches the debug overlay can change at run time.
    struct Options
    {
        bool wireframe = false;
        bool topMipOnly = true;     // mip chains are not uploaded yet, so this is always on
        bool keepAspect = true;     // letterbox the 16:9 picture instead of stretching it
    };

    // Renderer statistics for the debug overlay. Updated once per present on the GPU thread;
    // the overlay reads them on the same thread while it draws.
    struct Stats
    {
        static constexpr int kHistory = 240;
        Options options;
        uint64_t frame = 0;
        float frameMs[kHistory] = {};
        int historyPos = 0;
        uint32_t lastDraws = 0, lastSkipped = 0, lastResolves = 0;
        uint64_t totalDraws = 0, totalSkipped = 0, totalResolves = 0;
        size_t shaders = 0, shadersFailed = 0, psos = 0, psosFailed = 0;
        size_t textures = 0, renderTargets = 0, resolvedTextures = 0;
        uint32_t cpuViews = 0, viewDescriptorsThisFrame = 0;
        uint64_t uploadBytesThisFrame = 0;
        uint64_t cacheHits = 0, compiled = 0, compileFailures = 0;
        uint64_t textureUpdates = 0;
        uint64_t texturePartialUpdates = 0;    // updates that only uploaded changed tiles
        uint32_t pendingJobs = 0;        // shaders / pipelines still being built in the background     // textures uploaded again because the game changed them
        std::string cacheDir;
        std::string adapter;
        uint64_t dedicatedVram = 0, vramUsage = 0, vramBudget = 0;
        bool debugLayer = false;
        uint32_t backbufferWidth = 0, backbufferHeight = 0;
        std::vector<std::string> debugMessages;
    };

    // Creates device, swap chain and pipeline objects for the given window.
    // cacheDir receives compiled shader blobs. Returns false if D3D12 is unavailable.
    bool Init(void* hwnd, const std::string& cacheDir);
    void Shutdown();
    bool IsActive();

    void LoadShaderD3D(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate);
    void DrawD3D(uint32_t opcode, const uint32_t* packet, uint32_t count);
    void PresentD3D(uint32_t frontbuffer);

    Stats* GetStats();                 // GPU thread only; null without D3D12
    size_t ClearShaderCacheOnDisk();   // removes *.cso / *.hlsl from the cache folder
}
