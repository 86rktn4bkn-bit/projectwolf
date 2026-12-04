// Xenos texture fetch constants and conversion of guest texture data into host layouts.
#pragma once

#include <cstdint>
#include <vector>

namespace wolf::xenos
{
    enum class HostFormat
    {
        Unsupported, RGBA8, BC1, BC2, BC3, BC4, BC5, R8, RG8, R16F, RG16F, RGBA16F, R32F, RG32F, RGBA32F, RGBA16, RG16
    };

    struct TextureInfo
    {
        bool valid = false;
        uint32_t format = 0;          // Xenos TextureFormat
        uint32_t dimension = 1;       // 0 1D, 1 2D, 2 3D, 3 cube
        uint32_t width = 1, height = 1, depth = 1;
        uint32_t pitch = 0;           // texels (aligned to 32)
        bool tiled = false;
        uint32_t endian = 0;
        uint32_t baseAddress = 0;     // physical
        uint32_t mipAddress = 0;
        uint32_t swizzle = 0x688;     // 3 bits per component
        uint32_t clampX = 0, clampY = 0, clampZ = 0;
        uint32_t magFilter = 0, minFilter = 0, mipFilter = 0, anisoFilter = 0;
        uint32_t mipMinLevel = 0, mipMaxLevel = 0;
        bool packedMips = false;
        uint32_t signs = 0;
        bool numFormatInteger = false;
    };

    TextureInfo ParseTextureFetch(const uint32_t fetch[6]);
    HostFormat HostFormatFor(uint32_t xenosFormat);
    uint32_t BlockSize(uint32_t xenosFormat);    // texel block dimension (1 or 4)
    uint32_t BytesPerBlock(uint32_t xenosFormat);

    // Converts the top mip level (or one 3D slice / cube face) into a tightly packed host image.
    // Returns false for unsupported formats.
    // Bytes one 2D slice / cube face occupies in guest memory (page aligned).
    uint32_t TextureSliceBytes(const TextureInfo& info);

    // Block index of (x, y) in a tiled 2D surface (Xenos 32x32-block tiling).
    uint32_t TiledOffset2D(uint32_t x, uint32_t y, uint32_t widthInBlocks, uint32_t bytesPerBlock);
    // Guest endian swap of one block (1 = 8in16, 2 = 8in32, 3 = 16in32); its own inverse.
    void SwapBlock(uint8_t* p, uint32_t size, uint32_t endian);

    bool ConvertTexture(const TextureInfo& info, const uint8_t* guestMemory, uint32_t face,
                        HostFormat& outFormat, std::vector<uint8_t>& out, uint32_t& outRowPitch);

    // Mip levels: how many the fetch constant describes, the guest bytes of levels 1..n-1, and
    // the conversion of one level (logical size max(1, size >> level)).
    uint32_t TextureLevelCount(const TextureInfo& info);
    uint32_t TextureMipChainBytes(const TextureInfo& info);
    bool ConvertTextureLevel(const TextureInfo& info, const uint8_t* guestMemory, uint32_t face, uint32_t level,
                             HostFormat& outFormat, std::vector<uint8_t>& out, uint32_t& outRowPitch);
    // Converts a rectangle of one level, given in blocks (4x4 texels for compressed formats).
    bool ConvertTextureRegion(const TextureInfo& info, const uint8_t* guestMemory, uint32_t face, uint32_t level,
                              uint32_t xBlocks, uint32_t yBlocks, uint32_t wBlocks, uint32_t hBlocks,
                              HostFormat& outFormat, std::vector<uint8_t>& out, uint32_t& outRowPitch);
    // Guest bytes of one level of one face (physical address, size, storage pitch in blocks, packed tail).
    bool TextureLevelGuestRange(const TextureInfo& info, uint32_t face, uint32_t level, uint32_t& address, uint32_t& bytes,
                                uint32_t& pitchBlocks, bool& packed);
}
