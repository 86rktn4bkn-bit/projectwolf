// Renderer interface fed by the command processor. The current implementation only tracks
// state and presents the window; translating Xenos draws to D3D12 is the next milestone.
#pragma once

#include <cstdint>

namespace wolf
{
    bool RendererInit(bool headless);
    void RendererShutdown();
    void RendererOnRegisterWrite(uint32_t index, uint32_t value);
    void RendererLoadShader(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate);
    void RendererDraw(uint32_t opcode, const uint32_t* packet, uint32_t count);
    void RendererPresent(uint32_t frontbuffer, uint32_t width, uint32_t height);
    bool RendererPumpMessages();   // returns false when the window was closed
}
