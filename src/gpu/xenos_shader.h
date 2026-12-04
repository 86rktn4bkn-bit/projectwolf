// Xenos (Xbox 360 GPU) shader microcode -> HLSL (Shader Model 5.0) translator.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wolf::xenos
{
    enum class ShaderStage { Vertex, Pixel };

    struct VertexFetchInfo
    {
        uint32_t fetchSlot;   // vertex fetch constant index (0..95)
        uint32_t format;
        uint32_t stride;      // dwords
        int32_t offset;       // dwords
        bool isSigned, isInteger;
        int32_t expAdjust;
    };

    struct TextureFetchInfo
    {
        uint32_t slot;        // texture fetch constant index (0..31)
        uint32_t dimension;   // 0 1D, 1 2D, 2 3D, 3 cube
    };

    struct TranslatedShader
    {
        ShaderStage stage = ShaderStage::Vertex;
        bool ok = false;
        std::string error;
        std::string hlsl;
        std::vector<VertexFetchInfo> vertexFetches;
        std::vector<TextureFetchInfo> textures;
        uint32_t usedTextureMask = 0;      // bit per texture fetch slot
        uint32_t colorTargetMask = 0;      // pixel shader outputs
        bool writesDepth = false;
        bool usesKill = false;
        bool writesPointSize = false;
        bool structured = false;           // straight-line code (no loops/calls/jumps): safe to optimise
        uint32_t interpolatorMask = 0;     // vertex shader exports 0..15
        uint32_t instructionCount = 0;
    };

    // words: shader microcode as 32-bit values (already converted to host order).
    TranslatedShader Translate(ShaderStage stage, const uint32_t* words, uint32_t wordCount);

    // Human readable disassembly (debugging).
    std::string Disassemble(ShaderStage stage, const uint32_t* words, uint32_t wordCount);
}
