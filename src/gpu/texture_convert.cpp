#include "texture_convert.h"

#include <cstring>
#include <algorithm>

namespace wolf::xenos
{
    static uint32_t Bits(uint32_t v, int lo, int n) { return (v >> lo) & ((1u << n) - 1); }

    TextureInfo ParseTextureFetch(const uint32_t f[6])
    {
        TextureInfo t;
        t.valid = Bits(f[0], 0, 2) == 2;
        t.signs = Bits(f[0], 2, 8);
        t.clampX = Bits(f[0], 10, 3);
        t.clampY = Bits(f[0], 13, 3);
        t.clampZ = Bits(f[0], 16, 3);
        t.pitch = Bits(f[0], 22, 9) << 5;
        t.tiled = Bits(f[0], 31, 1);
        t.format = Bits(f[1], 0, 6);
        t.endian = Bits(f[1], 6, 2);
        t.baseAddress = Bits(f[1], 12, 20) << 12;
        t.dimension = Bits(f[5], 9, 2);
        switch (t.dimension)
        {
        case 0: t.width = Bits(f[2], 0, 24) + 1; break;
        case 1: case 3:
            t.width = Bits(f[2], 0, 13) + 1;
            t.height = Bits(f[2], 13, 13) + 1;
            t.depth = t.dimension == 3 ? 6 : Bits(f[2], 26, 6) + 1;
            break;
        case 2:
            t.width = Bits(f[2], 0, 11) + 1;
            t.height = Bits(f[2], 11, 11) + 1;
            t.depth = Bits(f[2], 22, 10) + 1;
            break;
        }
        t.numFormatInteger = Bits(f[3], 0, 1);
        t.swizzle = Bits(f[3], 1, 12);
        t.magFilter = Bits(f[3], 19, 2);
        t.minFilter = Bits(f[3], 21, 2);
        t.mipFilter = Bits(f[3], 23, 2);
        t.anisoFilter = Bits(f[3], 25, 3);
        t.mipMinLevel = Bits(f[4], 2, 4);
        t.mipMaxLevel = Bits(f[4], 6, 4);
        t.packedMips = Bits(f[5], 11, 1);
        t.mipAddress = Bits(f[5], 12, 20) << 12;

        // Colour-grading curves (256x1, linear): the game's generator (sub_828F8D60) writes 8-bit
        // RGBA texels, but the fetch constants say DXT4_5 / 32_FLOAT. Read as DXT5 the curve turns
        // the whole picture into colour bands. Treat them as 8888 (halves swapped) and as 8-bit
        // data; the result matches the grading seen in videos of the build. Cause unexplained.
        if (!t.tiled && t.height == 1 && t.dimension == 1)
        {
            if (t.format == 20) { t.format = 6; t.endian = 3; }
            else if (t.format == 36) { t.format = 2; t.endian = 0; t.swizzle = 0x000; }
        }
        return t;
    }

    HostFormat HostFormatFor(uint32_t fmt)
    {
        switch (fmt)
        {
        case 2: return HostFormat::R8;          // k_8
        case 4: case 3: case 15: return HostFormat::RGBA8; // 5_6_5, 1_5_5_5, 4_4_4_4 (expanded)
        case 6: case 14: case 62: return HostFormat::RGBA8; // 8_8_8_8 (+ gamma/edram variants)
        case 7: return HostFormat::RGBA8;       // 2_10_10_10 (lossy)
        case 10: return HostFormat::RG8;        // 8_8
        case 18: case 51: return HostFormat::BC1;
        case 19: case 52: return HostFormat::BC2;
        case 20: case 53: return HostFormat::BC3;
        case 49: return HostFormat::BC5;        // DXN
        case 59: return HostFormat::BC4;        // DXT5A
        case 24: return HostFormat::RGBA8;      // 16 (normalized, lossy)
        case 25: return HostFormat::RG16;
        case 26: return HostFormat::RGBA16;
        case 30: return HostFormat::R16F;
        case 31: return HostFormat::RG16F;
        case 32: return HostFormat::RGBA16F;
        case 36: return HostFormat::R32F;
        case 37: return HostFormat::RG32F;
        case 38: return HostFormat::RGBA32F;
        default: return HostFormat::Unsupported;
        }
    }

    uint32_t BlockSize(uint32_t fmt)
    {
        switch (fmt)
        {
        case 18: case 19: case 20: case 49: case 51: case 52: case 53: case 58: case 59: case 60: return 4;
        default: return 1;
        }
    }

    uint32_t BytesPerBlock(uint32_t fmt)
    {
        switch (fmt)
        {
        case 0: case 1: case 2: case 8: case 9: return 1;
        case 3: case 4: case 5: case 10: case 15: case 24: case 27: case 30: return 2;
        case 18: case 58: case 59: case 60: return 8;   // DXT1, DXT3A, DXT5A, CTX1
        case 19: case 20: case 49: return 16;
        case 26: case 29: case 32: case 34: case 37: return 8;
        case 35: case 38: return 16;
        case 57: return 12;
        default: return 4;
        }
    }

    // Texel (block) offset of (x, y) inside a tiled 2D surface (XGAddress2DTiledOffset).
    uint32_t TiledOffset2D(uint32_t x, uint32_t y, uint32_t widthInBlocks, uint32_t bytesPerBlock)
    {
        uint32_t alignedWidth = (widthInBlocks + 31) & ~31u;
        uint32_t logBpp = (bytesPerBlock >> 2) + ((bytesPerBlock >> 1) >> (bytesPerBlock >> 2));
        uint32_t macro = ((x >> 5) + (y >> 5) * (alignedWidth >> 5)) << (logBpp + 7);
        uint32_t micro = ((x & 7) + ((y & 6) << 2)) << logBpp;
        uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + logBpp)) + ((y & 1) << 4);
        return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
                (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> logBpp;
    }

    void SwapBlock(uint8_t* p, uint32_t size, uint32_t endian)
    {
        if (endian == 1) // 8in16
            for (uint32_t i = 0; i + 1 < size; i += 2) std::swap(p[i], p[i + 1]);
        else if (endian == 2) // 8in32
            for (uint32_t i = 0; i + 3 < size; i += 4) { std::swap(p[i], p[i + 3]); std::swap(p[i + 1], p[i + 2]); }
        else if (endian == 3) // 16in32
            for (uint32_t i = 0; i + 3 < size; i += 4) { std::swap(p[i], p[i + 2]); std::swap(p[i + 1], p[i + 3]); }
    }

    static uint8_t Expand(uint32_t v, uint32_t bits) { return uint8_t((v * 255 + ((1u << bits) - 1) / 2) / ((1u << bits) - 1)); }

    uint32_t TextureSliceBytes(const TextureInfo& t)
    {
        uint32_t bs = BlockSize(t.format), bpb = BytesPerBlock(t.format);
        if (!bs || !bpb) return 0;
        uint32_t wBlocks = (t.width + bs - 1) / bs, hBlocks = (t.height + bs - 1) / bs;
        uint32_t pitchBlocks = std::max<uint32_t>((t.pitch ? t.pitch : t.width) / bs, wBlocks);
        uint32_t alignedH = (hBlocks + 31) & ~31u;
        uint32_t sliceBytes = (t.tiled ? ((pitchBlocks + 31) & ~31u) * alignedH : pitchBlocks * hBlocks) * bpb;
        return (sliceBytes + 4095) & ~4095u;
    }

    namespace
    {
        uint32_t Log2Ceil(uint32_t v) { uint32_t l = 0; while ((1u << l) < v) l++; return l; }
        uint32_t Pow2Ceil(uint32_t v) { return 1u << Log2Ceil(std::max(v, 1u)); }

        // Texel offset of a level inside the packed mip tail (one 32x32-block tile holding every
        // level whose shorter side is at most 16 texels). Returns false if the level is not packed.
        bool PackedOffset(uint32_t width, uint32_t height, uint32_t level, uint32_t& x, uint32_t& y)
        {
            uint32_t lw = Log2Ceil(width), lh = Log2Ceil(height);
            uint32_t ls = std::min(lw, lh);
            if (ls > 4 + level) return false;
            uint32_t base = ls > 4 ? ls - 4 : 0;
            uint32_t pm = level - base;
            if (pm < 3)
            {
                if (lw > lh) { x = 0; y = 16 >> pm; }
                else { x = 16 >> pm; y = 0; }
            }
            else
            {
                uint32_t off = (1u << ((lw > lh ? lw : lh) - base)) >> (pm - 2);
                if (lw > lh) { x = off; y = 0; }
                else { x = 0; y = off; }
            }
            return true;
        }

        struct LevelLayout
        {
            uint32_t address = 0;              // physical address of the level (or of the packed tail)
            uint32_t pitchBlocks = 0;          // storage row pitch
            uint32_t xBlocks = 0, yBlocks = 0; // offset inside the packed tail
            uint32_t width = 1, height = 1;    // logical size of the level (texels)
            uint32_t faceBytes = 0;            // distance between cube faces / array slices
        };

        uint32_t LevelBytes(const TextureInfo& t, uint32_t w, uint32_t h, uint32_t& pitchBlocks)
        {
            uint32_t bs = BlockSize(t.format), bpb = BytesPerBlock(t.format);
            uint32_t wb = (w + bs - 1) / bs, hb = (h + bs - 1) / bs;
            // tiled: 32x32-block tiles; linear: rows aligned to 256 bytes
            pitchBlocks = t.tiled ? ((wb + 31) & ~31u) : std::max(1u, (((wb * bpb) + 255) & ~255u) / bpb);
            uint32_t rows = t.tiled ? ((hb + 31) & ~31u) : hb;
            return ((pitchBlocks * rows * bpb) + 4095) & ~4095u;
        }

        bool GetLevelLayout(const TextureInfo& t, uint32_t level, LevelLayout& L)
        {
            uint32_t bs = BlockSize(t.format);
            L.width = std::max(1u, t.width >> level);
            L.height = std::max(1u, t.height >> level);
            uint32_t px = 0, py = 0;
            bool packed = t.packedMips && PackedOffset(t.width, t.height, level, px, py);
            if (level == 0)
            {
                L.address = t.baseAddress & 0x1FFFFFFF;
                L.faceBytes = TextureSliceBytes(t);
                uint32_t wb = (t.width + bs - 1) / bs;
                L.pitchBlocks = std::max<uint32_t>((t.pitch ? t.pitch : t.width) / bs, wb);
                if (packed) { L.pitchBlocks = std::max(L.pitchBlocks, 32u); L.xBlocks = px / bs; L.yBlocks = py / bs; }
                return true;
            }
            if (!t.mipAddress) return false;
            // mips are stored with power-of-two sizes, one after another, each page aligned
            uint32_t pw = Pow2Ceil(t.width), ph = Pow2Ceil(t.height);
            uint32_t offset = 0;
            for (uint32_t l = 1; l < level; l++)
            {
                uint32_t qx, qy;
                if (t.packedMips && PackedOffset(t.width, t.height, l, qx, qy)) break;   // the tail holds the rest
                uint32_t pitch;
                offset += LevelBytes(t, std::max(1u, pw >> l), std::max(1u, ph >> l), pitch) * (t.dimension == 3 ? 6 : 1);
            }
            uint32_t storeLevel = level;
            if (packed)
            {
                // the tail is laid out like the first packed level
                uint32_t first = level;
                while (first > 1)
                {
                    uint32_t qx, qy;
                    if (!PackedOffset(t.width, t.height, first - 1, qx, qy)) break;
                    first--;
                }
                storeLevel = first;
                L.xBlocks = px / bs;
                L.yBlocks = py / bs;
            }
            L.address = (t.mipAddress & 0x1FFFFFFF) + offset;
            L.faceBytes = LevelBytes(t, std::max(1u, pw >> storeLevel), std::max(1u, ph >> storeLevel), L.pitchBlocks);
            if (packed && t.tiled) L.pitchBlocks = std::max(L.pitchBlocks, 32u);
            return true;
        }
    }

    uint32_t TextureLevelCount(const TextureInfo& t)
    {
        if (!t.mipAddress) return 1;
        uint32_t maxLevels = Log2Ceil(std::max(t.width, t.height)) + 1;
        return std::clamp<uint32_t>(t.mipMaxLevel + 1, 1, maxLevels);
    }

    uint32_t TextureMipChainBytes(const TextureInfo& t)
    {
        uint32_t n = TextureLevelCount(t);
        if (n <= 1) return 0;
        LevelLayout L;
        if (!GetLevelLayout(t, n - 1, L)) return 0;
        return (L.address - (t.mipAddress & 0x1FFFFFFF)) + L.faceBytes * (t.dimension == 3 ? 6 : 1);
    }

    bool ConvertTexture(const TextureInfo& t, const uint8_t* mem, uint32_t face, HostFormat& outFormat,
                        std::vector<uint8_t>& out, uint32_t& outRowPitch)
    {
        return ConvertTextureLevel(t, mem, face, 0, outFormat, out, outRowPitch);
    }

    bool ConvertTextureLevel(const TextureInfo& t, const uint8_t* mem, uint32_t face, uint32_t level, HostFormat& outFormat,
                             std::vector<uint8_t>& out, uint32_t& outRowPitch)
    {
        return ConvertTextureRegion(t, mem, face, level, 0, 0, ~0u, ~0u, outFormat, out, outRowPitch);
    }

    bool TextureLevelGuestRange(const TextureInfo& t, uint32_t face, uint32_t level, uint32_t& address, uint32_t& bytes,
                                uint32_t& pitchBlocks, bool& packed)
    {
        LevelLayout L;
        if (!GetLevelLayout(t, level, L)) return false;
        address = L.address + face * L.faceBytes;
        bytes = L.faceBytes;
        pitchBlocks = L.pitchBlocks;
        packed = L.xBlocks || L.yBlocks;
        return true;
    }

    bool ConvertTextureRegion(const TextureInfo& t, const uint8_t* mem, uint32_t face, uint32_t level,
                              uint32_t x0, uint32_t y0, uint32_t regionW, uint32_t regionH,
                              HostFormat& outFormat, std::vector<uint8_t>& out, uint32_t& outRowPitch)
    {
        outFormat = HostFormatFor(t.format);
        if (outFormat == HostFormat::Unsupported) return false;
        LevelLayout L;
        if (!GetLevelLayout(t, level, L)) return false;
        uint32_t bs = BlockSize(t.format), bpb = BytesPerBlock(t.format);
        uint32_t levelW = (L.width + bs - 1) / bs, levelH = (L.height + bs - 1) / bs;
        if (x0 >= levelW || y0 >= levelH) return false;
        uint32_t wBlocks = std::min(regionW, levelW - x0), hBlocks = std::min(regionH, levelH - y0);
        uint32_t base = L.address + face * L.faceBytes;

        bool expand = (t.format == 3 || t.format == 4 || t.format == 15 || t.format == 7 || t.format == 24);
        uint32_t outBpb = expand ? 4 : bpb;
        outRowPitch = wBlocks * outBpb;
        out.assign(size_t(outRowPitch) * hBlocks, 0);

        uint8_t block[16];
        for (uint32_t y = 0; y < hBlocks; y++)
        {
            for (uint32_t x = 0; x < wBlocks; x++)
            {
                uint32_t bx = x0 + x + L.xBlocks, by = y0 + y + L.yBlocks;
                uint32_t blockIndex = t.tiled ? TiledOffset2D(bx, by, L.pitchBlocks, bpb) : by * L.pitchBlocks + bx;
                uint64_t src = uint64_t(base) + uint64_t(blockIndex) * bpb;
                if (src + bpb > 0x20000000) continue;
                memcpy(block, mem + src, bpb);
                SwapBlock(block, bpb, t.endian);
                uint8_t* dst = &out[size_t(y) * outRowPitch + size_t(x) * outBpb];
                if (!expand)
                {
                    memcpy(dst, block, bpb);   // components in Xenos order (X = lowest bits)
                    continue;
                }
                uint32_t v = block[0] | (block[1] << 8) | (bpb > 2 ? (block[2] << 16) | (block[3] << 24) : 0);
                switch (t.format)
                {
                case 4: // 5_6_5
                    dst[0] = Expand(v & 31, 5); dst[1] = Expand((v >> 5) & 63, 6); dst[2] = Expand((v >> 11) & 31, 5); dst[3] = 255; break;
                case 3: // 1_5_5_5
                    dst[0] = Expand(v & 31, 5); dst[1] = Expand((v >> 5) & 31, 5); dst[2] = Expand((v >> 10) & 31, 5); dst[3] = (v & 0x8000) ? 255 : 0; break;
                case 15: // 4_4_4_4
                    dst[0] = Expand(v & 15, 4); dst[1] = Expand((v >> 4) & 15, 4); dst[2] = Expand((v >> 8) & 15, 4); dst[3] = Expand(v >> 12, 4); break;
                case 7: // 2_10_10_10
                    dst[0] = uint8_t((v & 1023) >> 2); dst[1] = uint8_t(((v >> 10) & 1023) >> 2); dst[2] = uint8_t(((v >> 20) & 1023) >> 2); dst[3] = Expand(v >> 30, 2); break;
                case 24: // 16
                    dst[0] = dst[1] = dst[2] = uint8_t(v >> 8); dst[3] = 255; break;
                }
            }
        }
        return true;
    }
}
