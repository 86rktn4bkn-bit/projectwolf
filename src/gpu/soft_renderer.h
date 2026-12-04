// Software reference renderer for debugging without a GPU (Linux container, CI machines).
//
// WOLF_SOFTFRAME=<seconds>[:<frames>] captures <frames> frames (default 2) starting at the
// first present after <seconds>: every draw runs the Xenos microcode on the CPU (interpreter),
// is rasterised into the same render target model as the D3D12 renderer (render targets keyed
// by EDRAM base + format, resolves keyed by destination address) and the presented image plus
// every resolve are written as PNG files to <exe>/softframe/. Slow (seconds per frame), but it
// shows what the D3D12 renderer should show. Local only: the images come from the game.
#pragma once

#include <cstdint>

namespace wolf::soft
{
    bool Enabled();
    void OnShader(uint32_t type, const uint32_t* words, uint32_t count);
    void OnDraw(uint32_t opcode, const uint32_t* packet, uint32_t count);
    void OnPresent(uint32_t frontbuffer);
}
