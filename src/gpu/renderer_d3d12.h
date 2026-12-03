// Direct3D 12 backend (Windows only). Called from the renderer front end in renderer_window.cpp.
#pragma once

#include <cstdint>
#include <string>

namespace wolf::d3d12
{
    // Creates device, swap chain and pipeline objects for the given window.
    // cacheDir receives compiled shader blobs. Returns false if D3D12 is unavailable.
    bool Init(void* hwnd, const std::string& cacheDir);
    void Shutdown();
    bool IsActive();

    void LoadShaderD3D(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate);
    void DrawD3D(uint32_t opcode, const uint32_t* packet, uint32_t count);
    void PresentD3D(uint32_t frontbuffer);
}
