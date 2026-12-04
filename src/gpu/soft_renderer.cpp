// Software reference renderer (see soft_renderer.h). The shader interpreter follows the same
// microcode semantics as the HLSL translator (xenos_shader.cpp); the draw, render target and
// resolve logic mirrors renderer_d3d12.cpp so both can be compared.
#include "soft_renderer.h"
#include <set>
#include "gpu.h"
#include "texture_convert.h"
#include "xenos_regs.h"
#include "xenos_shader.h"
#include "../core/guest.h"
#include "../core/log.h"
#include "../core/memory.h"
#include "../core/platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#ifdef __linux__
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace wolf::soft
{
    using namespace xenos;

    namespace
    {
        // ------------------------------------------------------------------ basics

        struct V4
        {
            float v[4] = { 0, 0, 0, 0 };
            float& operator[](int i) { return v[i]; }
            float operator[](int i) const { return v[i]; }
        };

        V4 Make(float x, float y, float z, float w) { V4 r; r[0] = x; r[1] = y; r[2] = z; r[3] = w; return r; }
        uint32_t Bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }
        uint32_t Reg(uint32_t r) { return GpuReadRegister(r); }
        float RegF(uint32_t r) { uint32_t v = Reg(r); float f; memcpy(&f, &v, 4); return f; }
        float Sat(float v) { return v < 0 ? 0 : v > 1 ? 1 : (v == v ? v : 0); }

        float HalfToFloat(uint16_t h)
        {
            uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
            float f;
            if (e == 0) f = std::ldexp(float(m), -24);
            else if (e == 31) f = m ? NAN : INFINITY;
            else f = std::ldexp(float(m | 1024), int(e) - 25);
            return s ? -f : f;
        }

        const uint8_t* Physical(uint32_t addr, uint32_t size)
        {
            addr &= 0x1FFFFFFF;
            if (uint64_t(addr) + size > 0x20000000ull) return nullptr;
            return g_base + kPhysicalHeapBase + addr;
        }

        uint32_t Swap32(uint32_t v, uint32_t e)
        {
            if (e == 2) return __builtin_bswap32(v);
            if (e == 1) return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
            if (e == 3) return (v << 16) | (v >> 16);
            return v;
        }

        // ------------------------------------------------------------------ textures

        struct Texture
        {
            uint32_t width = 0, height = 0, faces = 1;
            std::vector<float> texels;     // RGBA float, faces * height * width
            struct Level { uint32_t width, height; std::vector<float> texels; };
            std::vector<Level> mips;       // levels 1.. (2D only)
            uint32_t swizzle = 0x688;      // xenos component select (0-3, 4 = 0, 5 = 1); 0x688 = identity
        };

        void DecodeBc1Block(const uint8_t* b, uint8_t out[16][4], bool bc1)
        {
            uint16_t c0 = uint16_t(b[0] | (b[1] << 8)), c1 = uint16_t(b[2] | (b[3] << 8));
            uint8_t pal[4][4];
            auto expand = [](uint16_t c, uint8_t* p) {
                p[0] = uint8_t(((c >> 11) & 31) * 255 / 31);
                p[1] = uint8_t(((c >> 5) & 63) * 255 / 63);
                p[2] = uint8_t((c & 31) * 255 / 31);
                p[3] = 255;
            };
            expand(c0, pal[0]);
            expand(c1, pal[1]);
            for (int i = 0; i < 3; i++)
            {
                if (c0 > c1 || !bc1)
                {
                    pal[2][i] = uint8_t((2 * pal[0][i] + pal[1][i]) / 3);
                    pal[3][i] = uint8_t((pal[0][i] + 2 * pal[1][i]) / 3);
                }
                else
                {
                    pal[2][i] = uint8_t((pal[0][i] + pal[1][i]) / 2);
                    pal[3][i] = 0;
                }
            }
            pal[2][3] = 255;
            pal[3][3] = (c0 > c1 || !bc1) ? 255 : 0;
            uint32_t idx = uint32_t(b[4] | (b[5] << 8) | (b[6] << 16) | (uint32_t(b[7]) << 24));
            for (int i = 0; i < 16; i++) memcpy(out[i], pal[(idx >> (2 * i)) & 3], 4);
        }

        void DecodeAlphaBlock(const uint8_t* b, uint8_t out[16])
        {
            uint8_t a[8] = { b[0], b[1] };
            if (a[0] > a[1]) for (int i = 1; i < 7; i++) a[i + 1] = uint8_t(((7 - i) * a[0] + i * a[1]) / 7);
            else
            {
                for (int i = 1; i < 5; i++) a[i + 1] = uint8_t(((5 - i) * a[0] + i * a[1]) / 5);
                a[6] = 0;
                a[7] = 255;
            }
            uint64_t bits = 0;
            for (int i = 0; i < 6; i++) bits |= uint64_t(b[2 + i]) << (8 * i);
            for (int i = 0; i < 16; i++) out[i] = a[(bits >> (3 * i)) & 7];
        }

        // Converts one face with the shared converter and expands it to float RGBA.
        bool DecodeLevel(const TextureInfo& t, uint32_t face, uint32_t level, uint32_t w, uint32_t h, float* dst)
        {
            HostFormat hf;
            std::vector<uint8_t> px;
            uint32_t rowPitch;
            if (!ConvertTextureLevel(t, g_base + kPhysicalHeapBase, face, level, hf, px, rowPitch)) return false;
            auto put = [&](uint32_t x, uint32_t y, float r, float g, float b, float a) {
                if (x >= w || y >= h) return;
                float* p = dst + (size_t(y) * w + x) * 4;
                p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            };
            uint32_t rows = rowPitch ? uint32_t(px.size() / rowPitch) : 0;
            switch (hf)
            {
            case HostFormat::BC1: case HostFormat::BC2: case HostFormat::BC3: case HostFormat::BC4: case HostFormat::BC5:
            {
                uint32_t blockBytes = (hf == HostFormat::BC1 || hf == HostFormat::BC4) ? 8 : 16;
                for (uint32_t by = 0; by < rows; by++)
                    for (uint32_t bx = 0; bx * blockBytes < rowPitch; bx++)
                    {
                        const uint8_t* b = &px[size_t(by) * rowPitch + size_t(bx) * blockBytes];
                        uint8_t c[16][4];
                        if (hf == HostFormat::BC1) DecodeBc1Block(b, c, true);
                        else if (hf == HostFormat::BC2)
                        {
                            DecodeBc1Block(b + 8, c, false);
                            for (int i = 0; i < 16; i++) c[i][3] = uint8_t(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
                        }
                        else if (hf == HostFormat::BC3)
                        {
                            DecodeBc1Block(b + 8, c, false);
                            uint8_t a[16];
                            DecodeAlphaBlock(b, a);
                            for (int i = 0; i < 16; i++) c[i][3] = a[i];
                        }
                        else if (hf == HostFormat::BC4)
                        {
                            uint8_t r[16];
                            DecodeAlphaBlock(b, r);
                            for (int i = 0; i < 16; i++) { c[i][0] = r[i]; c[i][1] = 0; c[i][2] = 0; c[i][3] = 255; }
                        }
                        else
                        {
                            uint8_t r[16], g[16];
                            DecodeAlphaBlock(b, r);
                            DecodeAlphaBlock(b + 8, g);
                            for (int i = 0; i < 16; i++) { c[i][0] = r[i]; c[i][1] = g[i]; c[i][2] = 0; c[i][3] = 255; }
                        }
                        for (int i = 0; i < 16; i++)
                            put(bx * 4 + (i & 3), by * 4 + (i >> 2), c[i][0] / 255.0f, c[i][1] / 255.0f, c[i][2] / 255.0f, c[i][3] / 255.0f);
                    }
                return true;
            }
            default: break;
            }
            for (uint32_t y = 0; y < rows && y < h; y++)
            {
                const uint8_t* row = &px[size_t(y) * rowPitch];
                for (uint32_t x = 0; x < w; x++)
                {
                    switch (hf)
                    {
                    case HostFormat::RGBA8: { const uint8_t* p = row + x * 4; put(x, y, p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f); break; }
                    case HostFormat::R8: put(x, y, row[x] / 255.0f, 0, 0, 1); break;
                    case HostFormat::RG8: put(x, y, row[x * 2] / 255.0f, row[x * 2 + 1] / 255.0f, 0, 1); break;
                    case HostFormat::R16F: { uint16_t a; memcpy(&a, row + x * 2, 2); put(x, y, HalfToFloat(a), 0, 0, 1); break; }
                    case HostFormat::RG16F: { uint16_t a[2]; memcpy(a, row + x * 4, 4); put(x, y, HalfToFloat(a[0]), HalfToFloat(a[1]), 0, 1); break; }
                    case HostFormat::RGBA16F: { uint16_t a[4]; memcpy(a, row + x * 8, 8); put(x, y, HalfToFloat(a[0]), HalfToFloat(a[1]), HalfToFloat(a[2]), HalfToFloat(a[3])); break; }
                    case HostFormat::R32F: { float a; memcpy(&a, row + x * 4, 4); put(x, y, a, 0, 0, 1); break; }
                    case HostFormat::RG32F: { float a[2]; memcpy(a, row + x * 8, 8); put(x, y, a[0], a[1], 0, 1); break; }
                    case HostFormat::RGBA32F: { float a[4]; memcpy(a, row + x * 16, 16); put(x, y, a[0], a[1], a[2], a[3]); break; }
                    case HostFormat::RGBA16: { uint16_t a[4]; memcpy(a, row + x * 8, 8); put(x, y, a[0] / 65535.0f, a[1] / 65535.0f, a[2] / 65535.0f, a[3] / 65535.0f); break; }
                    case HostFormat::RG16: { uint16_t a[2]; memcpy(a, row + x * 4, 4); put(x, y, a[0] / 65535.0f, a[1] / 65535.0f, 0, 1); break; }
                    default: return false;
                    }
                }
            }
            return true;
        }

        bool DecodeFace(const TextureInfo& t, uint32_t face, Texture& tex)
        {
            return DecodeLevel(t, face, 0, t.width, t.height, &tex.texels[size_t(face) * t.width * t.height * 4]);
        }

        // ------------------------------------------------------------------ render targets

        enum RtKind { kRGBA8, kRGB10A2, kRGBA16F, kRG16, kRGBA16, kRG16F, kR32F, kRG32F, kDepth };

        RtKind ColorKind(uint32_t xfmt)
        {
            switch (xfmt)
            {
            case 2: case 10: return kRGB10A2;
            case 3: case 12: case 7: return kRGBA16F;
            case 4: return kRG16;
            case 5: return kRGBA16;
            case 6: return kRG16F;
            case 14: return kR32F;
            case 15: return kRG32F;
            default: return kRGBA8;
            }
        }

        struct RenderTarget
        {
            uint32_t width = 0, height = 0;
            RtKind kind = kRGBA8;
            std::vector<float> data;       // RGBA per pixel, or depth per pixel
        };

        // What the target format keeps of a colour (unorm quantisation, missing channels).
        void StoreColor(RtKind k, float* p, const float* c)
        {
            auto q = [](float v, float levels) { return std::round(Sat(v) * levels) / levels; };
            switch (k)
            {
            case kRGBA8: for (int i = 0; i < 4; i++) p[i] = q(c[i], 255); break;
            case kRGB10A2: for (int i = 0; i < 3; i++) p[i] = q(c[i], 1023); p[3] = q(c[3], 3); break;
            case kRG16: p[0] = q(c[0], 65535); p[1] = q(c[1], 65535); p[2] = 0; p[3] = 1; break;
            case kRGBA16: for (int i = 0; i < 4; i++) p[i] = q(c[i], 65535); break;
            case kRG16F: case kRG32F: p[0] = c[0]; p[1] = c[1]; p[2] = 0; p[3] = 1; break;
            case kR32F: p[0] = c[0]; p[1] = 0; p[2] = 0; p[3] = 1; break;
            default: for (int i = 0; i < 4; i++) p[i] = c[i]; break;
            }
        }

        bool IsUnorm(RtKind k) { return k == kRGBA8 || k == kRGB10A2 || k == kRG16 || k == kRGBA16; }

        // ------------------------------------------------------------------ state

        struct ShaderEntry
        {
            uint32_t type = 0;
            std::vector<uint32_t> words;
            std::vector<uint64_t> cf;
            TranslatedShader info;
        };

        struct State
        {
            std::mutex lock;
            bool parsed = false;
            double startAt = -1;
            int framesWanted = 2;
            int capturing = 0;          // frames left to render (0 = idle)
            int frameIndex = 0;
            bool done = false;
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            std::unordered_map<uint64_t, ShaderEntry> shaders;
            uint64_t activeVs = 0, activePs = 0;
            std::map<uint64_t, RenderTarget> targets;
            std::unordered_map<uint32_t, Texture> resolved;
            std::unordered_map<uint64_t, Texture> textures;
            RenderTarget* lastColor = nullptr;
            uint32_t draws = 0, resolves = 0, pixels = 0, skipped = 0;
            std::string outDir;
        };

        State& S()
        {
            static State s;
            if (!s.parsed)
            {
                s.parsed = true;
                if (const char* e = getenv("WOLF_SOFTFRAME"))
                {
                    s.startAt = atof(e);
                    if (const char* c = strchr(e, ':')) s.framesWanted = std::max(1, atoi(c + 1));
                }
            }
            return s;
        }

        RenderTarget* GetTarget(uint32_t base, uint32_t xfmt, uint32_t width, uint32_t height, bool depth)
        {
            State& s = S();
            RtKind kind = depth ? kDepth : ColorKind(xfmt);
            uint64_t key = (uint64_t(depth) << 63) | (uint64_t(base) << 32) | (uint64_t(kind) << 24);
            auto it = s.targets.find(key);
            if (it != s.targets.end() && it->second.width >= width && it->second.height >= height) return &it->second;
            RenderTarget rt;
            if (it != s.targets.end())
            {
                width = std::max(width, it->second.width);
                height = std::max(height, it->second.height);
            }
            rt.width = std::max<uint32_t>(width, 16);
            rt.height = std::max<uint32_t>(height, 16);
            rt.kind = kind;
            rt.data.assign(size_t(rt.width) * rt.height * (depth ? 1 : 4), depth ? 1.0f : 0.0f);
            s.targets[key] = std::move(rt);
            return &s.targets[key];
        }

        // ------------------------------------------------------------------ PNG output

        uint32_t Crc(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFF)
        {
            static uint32_t table[256];
            static bool init = false;
            if (!init)
            {
                for (uint32_t i = 0; i < 256; i++)
                {
                    uint32_t v = i;
                    for (int k = 0; k < 8; k++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
                    table[i] = v;
                }
                init = true;
            }
            for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 255] ^ (c >> 8);
            return c;
        }

        // Uncompressed (stored deflate) RGB PNG.
        void WritePng(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgb)
        {
            std::vector<uint8_t> raw;
            raw.reserve(size_t(h) * (w * 3 + 1));
            for (uint32_t y = 0; y < h; y++)
            {
                raw.push_back(0);
                raw.insert(raw.end(), rgb.begin() + size_t(y) * w * 3, rgb.begin() + size_t(y + 1) * w * 3);
            }
            std::vector<uint8_t> z = { 0x78, 0x01 };
            uint32_t a = 1, b = 0;
            for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
            for (size_t off = 0; off < raw.size() || off == 0; off += 65535)
            {
                size_t n = std::min<size_t>(65535, raw.size() - off);
                bool last = off + n >= raw.size();
                z.push_back(last ? 1 : 0);
                z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8));
                z.push_back(uint8_t(~n)); z.push_back(uint8_t(~n >> 8));
                z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
                if (last) break;
            }
            uint32_t adler = (b << 16) | a;
            for (int i = 3; i >= 0; i--) z.push_back(uint8_t(adler >> (8 * i)));

            FILE* f = fopen(path.c_str(), "wb");
            if (!f) return;
            const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
            fwrite(sig, 1, 8, f);
            auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
                uint8_t len[4] = { uint8_t(data.size() >> 24), uint8_t(data.size() >> 16), uint8_t(data.size() >> 8), uint8_t(data.size()) };
                fwrite(len, 1, 4, f);
                std::vector<uint8_t> td(type, type + 4);
                td.insert(td.end(), data.begin(), data.end());
                fwrite(td.data(), 1, td.size(), f);
                uint32_t c = Crc(td.data(), td.size()) ^ 0xFFFFFFFF;
                uint8_t cb[4] = { uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c) };
                fwrite(cb, 1, 4, f);
            };
            std::vector<uint8_t> ihdr = { uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w),
                                          uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h), 8, 2, 0, 0, 0 };
            chunk("IHDR", ihdr);
            chunk("IDAT", z);
            chunk("IEND", {});
            fclose(f);
        }

        void SaveImage(const std::string& name, const float* rgba, uint32_t stride, uint32_t w, uint32_t h, uint32_t channels = 4)
        {
            State& s = S();
            std::vector<uint8_t> rgb(size_t(w) * h * 3);
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++)
                {
                    const float* p = rgba + (size_t(y) * stride + x) * channels;
                    for (int c = 0; c < 3; c++) rgb[(size_t(y) * w + x) * 3 + c] = uint8_t(Sat(channels == 1 ? p[0] : p[c]) * 255.0f + 0.5f);
                }
            WritePng(s.outDir + "/" + name, w, h, rgb);
        }

        // ------------------------------------------------------------------ texture binding

        struct Binding
        {
            const Texture* tex = nullptr;
            bool resolvedTex = false;
            uint32_t clampX = 0, clampY = 0;
            bool linear = false;
            float invW = 1, invH = 1;
        };

        const Texture* GetTexture(uint32_t slot, uint32_t dim, Binding& b)
        {
            State& s = S();
            uint32_t f[6];
            for (int i = 0; i < 6; i++) f[i] = Reg(SHADER_CONSTANT_FETCH_00_0 + slot * 6 + i);
            TextureInfo t = ParseTextureFetch(f);
            if (!t.valid) return nullptr;
            b.invW = 1.0f / float(t.width);
            b.invH = 1.0f / float(t.height);
            b.clampX = t.clampX;
            b.clampY = t.clampY;
            b.linear = t.magFilter != 0 || t.minFilter != 0;
            auto rit = s.resolved.find(t.baseAddress & 0x1FFFFFFF);
            if (rit != s.resolved.end() && dim != 2 && dim != 3)
            {
                static std::set<uint32_t> logged;
                if (logged.insert(t.baseAddress).second)
                    LOGI("Soft: resolve %08X sampled as fmt %u %ux%u pitch %u tiled %d endian %u", t.baseAddress, t.format, t.width, t.height,
                         t.pitch, int(t.tiled), t.endian);
                b.resolvedTex = true;
                return &rit->second;
            }
            if (dim == 2) return nullptr;
            uint64_t key = 1469598103934665603ull;
            for (uint32_t v : f) { key ^= v; key *= 1099511628211ull; }
            key ^= uint64_t(dim) << 60;
            auto it = s.textures.find(key);
            if (it != s.textures.end()) return it->second.width ? &it->second : nullptr;
            Texture& tex = s.textures[key];
            if (HostFormatFor(t.format) == HostFormat::Unsupported) return nullptr;
            Texture nt;
            nt.width = t.width;
            nt.height = t.height;
            nt.faces = dim == 3 ? 6 : 1;
            nt.swizzle = t.swizzle;
            nt.texels.assign(size_t(nt.faces) * nt.width * nt.height * 4, 0.0f);
            for (uint32_t face = 0; face < nt.faces; face++)
                if (!DecodeFace(t, face, nt)) return nullptr;
            if (dim != 3)
                for (uint32_t level = 1; level < TextureLevelCount(t); level++)
                {
                    Texture::Level L;
                    L.width = std::max(1u, t.width >> level);
                    L.height = std::max(1u, t.height >> level);
                    L.texels.assign(size_t(L.width) * L.height * 4, 0.0f);
                    if (!DecodeLevel(t, 0, level, L.width, L.height, L.texels.data())) break;
                    nt.mips.push_back(std::move(L));
                }
            if (t.format == 4 && t.width == 512)
            {
                std::string st;
                auto count = [](const std::vector<float>& v) { size_t n = 0; for (size_t i = 0; i < v.size(); i += 4) if (v[i] || v[i + 1] || v[i + 2]) n++; return n; };
                st += std::to_string(count(nt.texels));
                for (auto& L : nt.mips) st += " " + std::to_string(count(L.texels));
                LOGI("Software renderer: page table %08X non-zero texels per level: %s (mip address %08X)", t.baseAddress, st.c_str(), t.mipAddress);
                SaveImage("pagetable_l0.png", nt.texels.data(), nt.width, nt.width, nt.height);
                for (size_t li = 0; li < nt.mips.size(); li++)
                    SaveImage("pagetable_l" + std::to_string(li + 1) + ".png", nt.mips[li].texels.data(), nt.mips[li].width, nt.mips[li].width, nt.mips[li].height);
            }
            if (s.frameIndex == 0 && nt.width * nt.height <= 512 * 512)
            {
                char name[96];
                snprintf(name, sizeof(name), "tex_%08X_%ux%u_f%u%s.png", t.baseAddress, t.width, t.height, t.format, t.tiled ? "t" : "");
                SaveImage(name, nt.texels.data(), nt.width, nt.width, nt.height);
                if (t.height <= 4)
                {
                    const uint8_t* m = Physical(t.baseAddress, 64);
                    std::string hex;
                    for (int i = 0; m && i < 64; i++) { char h[4]; snprintf(h, sizeof(h), "%02X", m[i]); hex += h; if (i % 16 == 15) hex += ' '; }
                    LOGI("Software renderer: texture %08X %ux%u fmt %u packed %d mips %u-%u fetch %08X %08X %08X %08X %08X %08X: %s", t.baseAddress, t.width, t.height, t.format,
                         t.packedMips, t.mipMinLevel, t.mipMaxLevel, f[0], f[1], f[2], f[3], f[4], f[5], hex.c_str());
                }
            }
            tex = std::move(nt);
            return &tex;
        }

        float Wrap(float c, uint32_t mode, bool& border)
        {
            switch (mode)
            {
            case 0: return c - std::floor(c);
            case 1: { float t = c - 2.0f * std::floor(c * 0.5f); return t > 1.0f ? 2.0f - t : t; }
            case 2: case 4: return std::clamp(c, 0.0f, 1.0f);
            case 3: case 5: return std::clamp(std::fabs(c), 0.0f, 1.0f);
            default: if (c < 0 || c > 1) border = true; return c;
            }
        }

        struct LevelView { uint32_t width, height; const float* texels; };

        V4 Fetch(const LevelView& t, int x, int y)
        {
            x = std::clamp(x, 0, int(t.width) - 1);
            y = std::clamp(y, 0, int(t.height) - 1);
            const float* p = &t.texels[(size_t(y) * t.width + x) * 4];
            return Make(p[0], p[1], p[2], p[3]);
        }

        V4 Sample2D(const Binding& b, uint32_t face, float u, float v, float lod = 0.0f)
        {
            const Texture& tex = *b.tex;
            LevelView t{ tex.width, tex.height, &tex.texels[size_t(face) * tex.width * tex.height * 4] };
            int level = int(std::floor(lod + 0.5f));
            if (level > 0 && !tex.mips.empty() && face == 0)
            {
                const auto& L = tex.mips[std::min<size_t>(level, tex.mips.size()) - 1];
                t = { L.width, L.height, L.texels.data() };
            }
            bool border = false;
            u = Wrap(u, b.clampX, border);
            v = Wrap(v, b.clampY, border);
            if (border) return V4{};
            float fx = u * t.width, fy = v * t.height;
            V4 r;
            if (!b.linear)
            {
                int x = int(std::floor(fx)), y = int(std::floor(fy));
                if (b.clampX == 0) x = ((x % int(t.width)) + int(t.width)) % int(t.width);
                if (b.clampY == 0) y = ((y % int(t.height)) + int(t.height)) % int(t.height);
                r = Fetch(t, x, y);
            }
            else
            {
                fx -= 0.5f;
                fy -= 0.5f;
                int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
                float ax = fx - x0, ay = fy - y0;
                int x1 = x0 + 1, y1 = y0 + 1;
                auto wrapI = [](int c, int n, bool wrap) { return wrap ? ((c % n) + n) % n : c; };
                x0 = wrapI(x0, t.width, b.clampX == 0); x1 = wrapI(x1, t.width, b.clampX == 0);
                y0 = wrapI(y0, t.height, b.clampY == 0); y1 = wrapI(y1, t.height, b.clampY == 0);
                V4 a = Fetch(t, x0, y0), bb = Fetch(t, x1, y0), c = Fetch(t, x0, y1), d = Fetch(t, x1, y1);
                for (int i = 0; i < 4; i++)
                    r[i] = (a[i] * (1 - ax) + bb[i] * ax) * (1 - ay) + (c[i] * (1 - ax) + d[i] * ax) * ay;
            }
            if (b.resolvedTex) return r;
            V4 o;
            for (int i = 0; i < 4; i++)
            {
                uint32_t sel = (tex.swizzle >> (3 * i)) & 7;
                o[i] = sel < 4 ? r[sel] : sel == 4 ? 0.0f : 1.0f;
            }
            return o;
        }

        V4 SampleCube(const Binding& b, float dx, float dy, float dz)
        {
            float ax = std::fabs(dx), ay = std::fabs(dy), az = std::fabs(dz);
            uint32_t face;
            float sc, tc, ma;
            if (ax >= ay && ax >= az) { face = dx >= 0 ? 0 : 1; ma = ax; sc = dx >= 0 ? -dz : dz; tc = -dy; }
            else if (ay >= az) { face = dy >= 0 ? 2 : 3; ma = ay; sc = dx; tc = dy >= 0 ? dz : -dz; }
            else { face = dz >= 0 ? 4 : 5; ma = az; sc = dz >= 0 ? dx : -dx; tc = -dy; }
            if (ma <= 0) return V4{};
            Binding c = b;
            c.clampX = c.clampY = 2;
            return Sample2D(c, face, (sc / ma + 1) * 0.5f, (tc / ma + 1) * 0.5f);
        }

        // ------------------------------------------------------------------ shader interpreter

        enum CfOp
        {
            kNop = 0, kExec = 1, kExecEnd = 2, kCondExec = 3, kCondExecEnd = 4, kCondExecPred = 5,
            kCondExecPredEnd = 6, kLoopStart = 7, kLoopEnd = 8, kCondCall = 9, kReturn = 10,
            kCondJmp = 11, kAlloc = 12, kCondExecPredClean = 13, kCondExecPredCleanEnd = 14,
        };
        bool IsExec(uint32_t op) { return op == 1 || op == 2 || op == 3 || op == 4 || op == 5 || op == 6 || op == 13 || op == 14; }
        bool IsEnd(uint32_t op) { return op == 2 || op == 4 || op == 6 || op == 14; }

        std::vector<uint64_t> CollectCf(const std::vector<uint32_t>& w)
        {
            std::vector<uint64_t> cf;
            uint32_t furthest = 0;
            for (uint32_t i = 0; i + 2 < w.size(); i += 3)
            {
                uint64_t a = w[i] | (uint64_t(w[i + 1] & 0xFFFF) << 32);
                uint64_t b = (w[i + 1] >> 16) | (uint64_t(w[i + 2]) << 16);
                bool ended = false;
                for (uint64_t c : { a, b })
                {
                    cf.push_back(c);
                    uint32_t op = Bits(c, 44, 4);
                    if (op == kCondJmp || op == kCondCall) furthest = std::max(furthest, Bits(c, 0, 13));
                    if (IsEnd(op)) ended = true;
                }
                if (ended && furthest < cf.size()) break;
                if (cf.size() > 4096) break;
            }
            return cf;
        }

        struct DrawConsts
        {
            float c[256 * 4];
            uint32_t boolRegs[8];
            uint32_t loopRegs[32];
            Binding tex[32];
            float texInvW[32], texInvH[32];
        };

        int g_traceX = -1, g_traceY = -1;
        uint32_t g_triIn = 0, g_triCulled = 0, g_triOff = 0, g_depthFail = 0;
        bool g_tracing = false;
        int g_vtraceDraw = -1;
        int g_vtraceLeft = 0;

        struct Invocation
        {
            const ShaderEntry* sh = nullptr;
            const DrawConsts* k = nullptr;
            bool pixel = false;
            V4 r[64];
            bool p0 = false;
            int a0 = 0, aL = 0;
            float ps = 0, lod = 0;
            uint32_t lastVi = 0, lastSlot = 0, lastStride = 0;
            bool haveFull = false;
            V4 o[16], opos, opts, oc[4];
            float odepth = 0;
            bool killed = false;
            // texture LOD from neighbouring pixels: they run first and record their coordinates
            std::vector<float>* recordUV = nullptr;
            const std::vector<float>* nbX = nullptr;
            const std::vector<float>* nbY = nullptr;
            uint32_t fetchIndex = 0;

            const float* C(int i) const { return &k->c[std::clamp(i, 0, 255) * 4]; }
            bool BoolConst(uint32_t i) const { return (k->boolRegs[i / 32] >> (i % 32)) & 1; }

            V4 Source(uint32_t w1, uint32_t w2, uint32_t w0, int i, int& constSlot)
            {
                uint32_t reg = i == 1 ? Bits(w2, 16, 8) : i == 2 ? Bits(w2, 8, 8) : Bits(w2, 0, 8);
                bool temp = i == 1 ? Bits(w2, 31, 1) : i == 2 ? Bits(w2, 30, 1) : Bits(w2, 29, 1);
                V4 v;
                if (temp)
                {
                    int idx = (reg & 0x40) ? std::clamp(aL + int(reg & 0x3F), 0, 63) : int(reg & 0x3F);
                    v = r[idx];
                    if (reg & 0x80) for (int c = 0; c < 4; c++) v[c] = std::fabs(v[c]);
                }
                else
                {
                    int idx = int(reg);
                    if ((constSlot == 0 && Bits(w1, 31, 1)) || (constSlot == 1 && Bits(w1, 30, 1)))
                        idx += Bits(w1, 29, 1) ? a0 : aL;
                    const float* p = C(idx);
                    v = Make(p[0], p[1], p[2], p[3]);
                    if (Bits(w0, 7, 1)) for (int c = 0; c < 4; c++) v[c] = std::fabs(v[c]);
                    constSlot++;
                }
                return v;
            }

            static V4 Swz(const V4& v, uint32_t swz, bool neg)
            {
                V4 o;
                for (int c = 0; c < 4; c++) o[c] = v[((swz >> (2 * c)) + c) & 3] * (neg ? -1.0f : 1.0f);
                return o;
            }

            V4* ExportTarget(uint32_t reg)
            {
                if (!pixel)
                {
                    if (reg < 16) return &o[reg];
                    if (reg == 62) return &opos;
                    if (reg == 63) return &opts;
                    return nullptr;
                }
                if (reg < 4) return &oc[reg];
                return nullptr;
            }

            void Alu(uint32_t w0, uint32_t w1, uint32_t w2)
            {
                if (Bits(w1, 28, 1) && p0 != bool(Bits(w1, 27, 1))) return;   // predicated
                uint32_t vop = Bits(w2, 24, 5), sop = Bits(w0, 26, 6);
                int vsrc = (vop == 8 || vop == 9 || vop == 10 || vop == 19) ? 1 : (vop >= 11 && vop <= 14) || vop == 17 ? 3 : 2;
                bool scalarConstOp = sop >= 42 && sop <= 47;
                bool scalarUsed = sop != 50 && sop != 33;
                int constSlot = 0;
                V4 S[4];
                for (int i = 1; i <= vsrc; i++)
                {
                    uint32_t swz = i == 1 ? Bits(w1, 16, 8) : i == 2 ? Bits(w1, 8, 8) : Bits(w1, 0, 8);
                    bool neg = i == 1 ? Bits(w1, 26, 1) : i == 2 ? Bits(w1, 25, 1) : Bits(w1, 24, 1);
                    S[i] = Swz(Source(w1, w2, w0, i, constSlot), swz, neg);
                }
                float sa = 0, sb = 0;
                {
                    uint32_t swz = Bits(w1, 0, 8);
                    uint32_t ca = ((swz >> 6) + 3) & 3, cb = swz & 3;
                    float neg = Bits(w1, 24, 1) ? -1.0f : 1.0f;
                    if (scalarConstOp)
                    {
                        const float* c = C(int(Bits(w2, 0, 8)));
                        float cv = c[ca];
                        if (Bits(w0, 7, 1)) cv = std::fabs(cv);
                        uint32_t reg2 = (sop & 1) | (swz & 0x3C) | (Bits(w2, 29, 1) << 1);
                        sa = neg * cv;
                        sb = neg * r[reg2 & 0x3F][cb];
                    }
                    else if (scalarUsed)
                    {
                        int slot = constSlot;
                        V4 b = Source(w1, w2, w0, 3, slot);
                        sa = neg * b[ca];
                        sb = neg * b[cb];
                    }
                }

                const V4 &A = S[1], &B = S[2], &Cc = S[3];
                V4 v;
                bool vectorWrites = true;
                bool newP0Set = false, newP0 = false, a0Set = false;
                int newA0 = 0;
                switch (vop)
                {
                case 0: for (int c = 0; c < 4; c++) v[c] = A[c] + B[c]; break;
                case 1: for (int c = 0; c < 4; c++) v[c] = A[c] * B[c]; break;
                case 2: for (int c = 0; c < 4; c++) v[c] = std::max(A[c], B[c]); break;
                case 3: for (int c = 0; c < 4; c++) v[c] = std::min(A[c], B[c]); break;
                case 4: for (int c = 0; c < 4; c++) v[c] = A[c] == B[c] ? 1.0f : 0.0f; break;
                case 5: for (int c = 0; c < 4; c++) v[c] = A[c] > B[c] ? 1.0f : 0.0f; break;
                case 6: for (int c = 0; c < 4; c++) v[c] = A[c] >= B[c] ? 1.0f : 0.0f; break;
                case 7: for (int c = 0; c < 4; c++) v[c] = A[c] != B[c] ? 1.0f : 0.0f; break;
                case 8: for (int c = 0; c < 4; c++) v[c] = A[c] - std::floor(A[c]); break;
                case 9: for (int c = 0; c < 4; c++) v[c] = std::trunc(A[c]); break;
                case 10: for (int c = 0; c < 4; c++) v[c] = std::floor(A[c]); break;
                case 11: for (int c = 0; c < 4; c++) v[c] = A[c] * B[c] + Cc[c]; break;
                case 12: for (int c = 0; c < 4; c++) v[c] = A[c] == 0.0f ? B[c] : Cc[c]; break;
                case 13: for (int c = 0; c < 4; c++) v[c] = A[c] >= 0.0f ? B[c] : Cc[c]; break;
                case 14: for (int c = 0; c < 4; c++) v[c] = A[c] > 0.0f ? B[c] : Cc[c]; break;
                case 15: { float d = A[0] * B[0] + A[1] * B[1] + A[2] * B[2] + A[3] * B[3]; v = Make(d, d, d, d); break; }
                case 16: { float d = A[0] * B[0] + A[1] * B[1] + A[2] * B[2]; v = Make(d, d, d, d); break; }
                case 17: { float d = A[0] * B[0] + A[1] * B[1] + Cc[0]; v = Make(d, d, d, d); break; }
                case 18:
                {
                    float x = B[0], y = B[1], z = A[2];
                    float ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z);
                    float ma, sc, tc, face;
                    if (az >= ax && az >= ay) { ma = z; face = z < 0 ? 5.0f : 4.0f; sc = z < 0 ? -x : x; tc = -y; }
                    else if (ay >= ax) { ma = y; face = y < 0 ? 3.0f : 2.0f; sc = x; tc = y < 0 ? -z : z; }
                    else { ma = x; face = x < 0 ? 1.0f : 0.0f; sc = x < 0 ? z : -z; tc = -y; }
                    v = Make(tc, sc, 2.0f * std::fabs(ma), face);
                    break;
                }
                case 19: { float m = std::max(std::max(A[0], A[1]), std::max(A[2], A[3])); v = Make(m, m, m, m); break; }
                case 20: case 21: case 22: case 23:
                {
                    auto cmp = [vop](float a) { return vop == 20 ? a == 0 : vop == 21 ? a != 0 : vop == 22 ? a > 0 : a >= 0; };
                    newP0 = cmp(A[3]) && cmp(B[3]);
                    newP0Set = true;
                    float x = (cmp(A[0]) && cmp(B[0])) ? 0.0f : A[0] + 1.0f;
                    v = Make(x, x, x, x);
                    break;
                }
                case 24: case 25: case 26: case 27:
                {
                    bool kill = false;
                    for (int c = 0; c < 4; c++)
                        kill |= vop == 24 ? A[c] == B[c] : vop == 25 ? A[c] > B[c] : vop == 26 ? A[c] >= B[c] : A[c] != B[c];
                    if (kill && pixel) killed = true;
                    float k = kill ? 1.0f : 0.0f;
                    v = Make(k, k, k, k);
                    break;
                }
                case 28: v = Make(1.0f, A[1] * B[1], A[2], B[3]); break;
                case 29:
                    newA0 = int(std::clamp(std::floor(A[3] + 0.5f), -256.0f, 255.0f));
                    a0Set = true;
                    for (int c = 0; c < 4; c++) v[c] = std::max(A[c], B[c]);
                    break;
                default: vectorWrites = false; break;
                }
                if (Bits(w0, 24, 1)) for (int c = 0; c < 4; c++) v[c] = Sat(v[c]);

                float s = ps;
                auto fmax = 3.402823466e+38f;
                switch (sop)
                {
                case 0: s = sa + sb; break;
                case 1: s = sa + ps; break;
                case 2: s = sa * sb; break;
                case 3: s = sa * ps; break;
                case 4: s = (ps == -fmax || !std::isfinite(ps) || !std::isfinite(sb) || sb <= 0) ? -fmax : sa * ps; break;
                case 5: s = std::max(sa, sb); break;
                case 6: s = std::min(sa, sb); break;
                case 7: s = sa == 0 ? 1.0f : 0.0f; break;
                case 8: s = sa > 0 ? 1.0f : 0.0f; break;
                case 9: s = sa >= 0 ? 1.0f : 0.0f; break;
                case 10: s = sa != 0 ? 1.0f : 0.0f; break;
                case 11: s = sa - std::floor(sa); break;
                case 12: s = std::trunc(sa); break;
                case 13: s = std::floor(sa); break;
                case 14: s = std::exp2(sa); break;
                case 15: { float l = std::log2(sa); s = (std::isinf(l) && l < 0) ? -fmax : l; break; }
                case 16: s = std::log2(sa); break;
                case 17: { float q = 1.0f / sa; s = std::isinf(q) ? (q < 0 ? -fmax : fmax) : q; break; }
                case 18: { float q = 1.0f / sa; s = std::isinf(q) ? 0.0f : q; break; }
                case 19: s = 1.0f / sa; break;
                case 20: { float q = 1.0f / std::sqrt(sa); s = std::isinf(q) ? fmax : q; break; }
                case 21: { float q = 1.0f / std::sqrt(sa); s = std::isinf(q) ? 0.0f : q; break; }
                case 22: s = 1.0f / std::sqrt(sa); break;
                case 23: newA0 = int(std::clamp(std::floor(sa + 0.5f), -256.0f, 255.0f)); a0Set = true; s = std::max(sa, sb); break;
                case 24: newA0 = int(std::clamp(std::floor(sa), -256.0f, 255.0f)); a0Set = true; s = std::max(sa, sb); break;
                case 25: s = sa - sb; break;
                case 26: s = sa - ps; break;
                case 27: newP0 = sa == 0; newP0Set = true; s = newP0 ? 0.0f : 1.0f; break;
                case 28: newP0 = sa != 0; newP0Set = true; s = newP0 ? 0.0f : 1.0f; break;
                case 29: newP0 = sa > 0; newP0Set = true; s = newP0 ? 0.0f : 1.0f; break;
                case 30: newP0 = sa >= 0; newP0Set = true; s = newP0 ? 0.0f : 1.0f; break;
                case 31: newP0 = sa == 1.0f; newP0Set = true; s = newP0 ? 0.0f : (sa == 0 ? 1.0f : sa); break;
                case 32: newP0 = sa - 1.0f <= 0; newP0Set = true; s = newP0 ? 0.0f : sa - 1.0f; break;
                case 33: newP0 = false; newP0Set = true; s = fmax; break;
                case 34: newP0 = sa == 0; newP0Set = true; s = sa; break;
                case 35: case 36: case 37: case 38: case 39:
                {
                    bool k = sop == 35 ? sa == 0 : sop == 36 ? sa > 0 : sop == 37 ? sa >= 0 : sop == 38 ? sa != 0 : sa == 1.0f;
                    if (k && pixel) killed = true;
                    s = k ? 1.0f : 0.0f;
                    break;
                }
                case 40: s = std::sqrt(sa); break;
                case 42: case 43: s = sa * sb; break;
                case 44: case 45: s = sa + sb; break;
                case 46: case 47: s = sa - sb; break;
                case 48: s = std::sin(sa); break;
                case 49: s = std::cos(sa); break;
                case 50: s = ps; break;
                default: break;
                }
                if (Bits(w0, 25, 1)) s = Sat(s);

                uint32_t vmask = Bits(w0, 16, 4), smask = Bits(w0, 20, 4);
                if (Bits(w0, 15, 1))
                {
                    uint32_t dest = Bits(w0, 0, 6);
                    if (pixel && dest == 61)
                    {
                        if (vmask & 1) odepth = v[0];
                        else if (smask & 1) odepth = s;
                    }
                    else if (V4* t = ExportTarget(dest))
                        for (int c = 0; c < 4; c++)
                        {
                            if (vmask & (1 << c)) (*t)[c] = v[c];
                            else if (smask & (1 << c)) (*t)[c] = s;
                        }
                }
                else
                {
                    if (vmask && vectorWrites)
                    {
                        uint32_t d = Bits(w0, 0, 6);
                        int idx = Bits(w0, 6, 1) ? std::clamp(aL + int(d), 0, 63) : int(d);
                        for (int c = 0; c < 4; c++) if (vmask & (1 << c)) r[idx][c] = v[c];
                    }
                    if (smask)
                    {
                        uint32_t d = Bits(w0, 8, 6);
                        int idx = Bits(w0, 14, 1) ? std::clamp(aL + int(d), 0, 63) : int(d);
                        for (int c = 0; c < 4; c++) if (smask & (1 << c)) r[idx][c] = s;
                    }
                }
                ps = s;
                if (newP0Set) p0 = newP0;
                if (a0Set) a0 = newA0;
            }

            static float Comp(uint32_t v, uint32_t bits, bool isSigned, bool normalized)
            {
                if (normalized)
                {
                    if (!isSigned) return float(v) / float((1u << bits) - 1u);
                    int sv = int32_t(v << (32 - bits)) >> (32 - bits);
                    return std::max(float(sv) / float((1u << (bits - 1)) - 1u), -1.0f);
                }
                if (isSigned) return float(int32_t(v << (32 - bits)) >> (32 - bits));
                return float(v);
            }

            V4 VFetch(uint32_t addr, uint32_t endian, uint32_t format, bool isSigned, bool normalized, int expAdjust)
            {
                auto load = [&](uint32_t a) -> uint32_t {
                    const uint8_t* p = Physical(a & 0x1FFFFFFC, 4);
                    if (!p) return 0;
                    uint32_t raw;
                    memcpy(&raw, p, 4);
                    return Swap32(raw, endian);
                };
                auto asf = [](uint32_t u) { float f; memcpy(&f, &u, 4); return f; };
                V4 rr = Make(0, 0, 0, 1);
                uint32_t d0 = load(addr);
                switch (format)
                {
                case 6: rr = Make(Comp(d0 & 255, 8, isSigned, normalized), Comp((d0 >> 8) & 255, 8, isSigned, normalized),
                                  Comp((d0 >> 16) & 255, 8, isSigned, normalized), Comp(d0 >> 24, 8, isSigned, normalized)); break;
                case 7: rr = Make(Comp(d0 & 0x3FF, 10, isSigned, normalized), Comp((d0 >> 10) & 0x3FF, 10, isSigned, normalized),
                                  Comp((d0 >> 20) & 0x3FF, 10, isSigned, normalized), Comp(d0 >> 30, 2, isSigned, normalized)); break;
                case 16: rr = Make(Comp(d0 & 0x7FF, 11, isSigned, normalized), Comp((d0 >> 11) & 0x7FF, 11, isSigned, normalized),
                                   Comp(d0 >> 22, 10, isSigned, normalized), 1); break;
                case 17: rr = Make(Comp(d0 & 0x3FF, 10, isSigned, normalized), Comp((d0 >> 10) & 0x7FF, 11, isSigned, normalized),
                                   Comp(d0 >> 21, 11, isSigned, normalized), 1); break;
                case 25: rr = Make(Comp(d0 & 0xFFFF, 16, isSigned, normalized), Comp(d0 >> 16, 16, isSigned, normalized), 0, 1); break;
                case 26:
                {
                    uint32_t d1 = load(addr + 4);
                    rr = Make(Comp(d0 & 0xFFFF, 16, isSigned, normalized), Comp(d0 >> 16, 16, isSigned, normalized),
                              Comp(d1 & 0xFFFF, 16, isSigned, normalized), Comp(d1 >> 16, 16, isSigned, normalized));
                    break;
                }
                case 31: rr = Make(HalfToFloat(uint16_t(d0)), HalfToFloat(uint16_t(d0 >> 16)), 0, 1); break;
                case 32:
                {
                    uint32_t d1 = load(addr + 4);
                    rr = Make(HalfToFloat(uint16_t(d0)), HalfToFloat(uint16_t(d0 >> 16)), HalfToFloat(uint16_t(d1)), HalfToFloat(uint16_t(d1 >> 16)));
                    break;
                }
                case 33: rr = Make(isSigned ? float(int32_t(d0)) : float(d0), 0, 0, 1); break;
                case 34: { uint32_t d1 = load(addr + 4); rr = Make(isSigned ? float(int32_t(d0)) : float(d0), isSigned ? float(int32_t(d1)) : float(d1), 0, 1); break; }
                case 35: rr = Make(float(int32_t(d0)), float(int32_t(load(addr + 4))), float(int32_t(load(addr + 8))), float(int32_t(load(addr + 12)))); break;
                case 36: rr = Make(asf(d0), 0, 0, 1); break;
                case 37: rr = Make(asf(d0), asf(load(addr + 4)), 0, 1); break;
                case 38: rr = Make(asf(d0), asf(load(addr + 4)), asf(load(addr + 8)), asf(load(addr + 12))); break;
                case 57: rr = Make(asf(d0), asf(load(addr + 4)), asf(load(addr + 8)), 1); break;
                default: break;
                }
                if (expAdjust) for (int c = 0; c < 4; c++) rr[c] *= std::exp2(float(expAdjust));
                return rr;
            }

            void Fetch(uint32_t w0, uint32_t w1, uint32_t w2)
            {
                if (Bits(w1, 31, 1) && p0 != bool(Bits(w2, 31, 1))) return;
                uint32_t op = Bits(w0, 0, 5);
                uint32_t src = Bits(w0, 5, 6), dst = Bits(w0, 12, 6);
                int srcIdx = Bits(w0, 11, 1) ? std::clamp(aL + int(src), 0, 63) : int(src);
                int dstIdx = Bits(w0, 18, 1) ? std::clamp(aL + int(dst), 0, 63) : int(dst);
                uint32_t dstSwz = Bits(w1, 0, 12);
                V4 f;
                const V4 sr = r[srcIdx];
                if (op == 0)
                {
                    uint32_t slot = Bits(w0, 20, 5) * 3 + Bits(w0, 25, 2);
                    uint32_t srcSwz = Bits(w0, 30, 2);
                    bool isSigned = Bits(w1, 12, 1), isInt = Bits(w1, 13, 1), rounded = Bits(w1, 15, 1);
                    uint32_t format = Bits(w1, 16, 6);
                    int32_t exp = int32_t(Bits(w1, 24, 6) << 26) >> 26;
                    bool mini = Bits(w1, 30, 1);
                    uint32_t stride = Bits(w2, 0, 8);
                    int32_t offset = int32_t(Bits(w2, 8, 23) << 9) >> 9;
                    uint32_t vi;
                    if (mini && haveFull) { slot = lastSlot; stride = lastStride; vi = lastVi; }
                    else
                    {
                        float x = sr[srcSwz];
                        vi = uint32_t(int64_t(rounded ? std::round(x) : std::floor(x)));
                        lastVi = vi;
                        haveFull = true;
                        lastSlot = slot;
                        lastStride = stride;
                    }
                    uint32_t d0 = Reg(SHADER_CONSTANT_FETCH_00_0 + slot * 2), d1 = Reg(SHADER_CONSTANT_FETCH_00_0 + slot * 2 + 1);
                    uint32_t addr = (d0 & 0xFFFFFFFC) + (vi * stride + uint32_t(offset)) * 4;
                    f = VFetch(addr, d1 & 3, format, isSigned, !isInt, exp);
                    if (g_vtraceLeft > 0)
                        LOGI("  vfetch slot %u (const %08X %08X) vi %u stride %u off %d fmt %u addr %08X -> %g %g %g %g", slot, d0, d1, vi, stride,
                             offset, format, addr, f[0], f[1], f[2], f[3]);
                }
                else if (op == 1)
                {
                    uint32_t slot = Bits(w0, 20, 5);
                    bool denorm = Bits(w0, 25, 1);
                    uint32_t srcSwz = Bits(w0, 26, 6);
                    uint32_t dim = Bits(w2, 14, 2);
                    float ox = float(int32_t(Bits(w2, 16, 5) << 27) >> 27) * 0.5f;
                    float oy = float(int32_t(Bits(w2, 21, 5) << 27) >> 27) * 0.5f;
                    float tc[3];
                    for (int c = 0; c < 3; c++) tc[c] = sr[(srcSwz >> (2 * c)) & 3];
                    const Binding& b = k->tex[slot];
                    if (denorm) { tc[0] *= b.invW; tc[1] *= b.invH; }
                    if (!b.tex) f = V4{};
                    else if (dim == 3)
                    {
                        float s2 = (tc[0] - 1.5f) * 2.0f, t2 = (tc[1] - 1.5f) * 2.0f;
                        int face = int(tc[2] + 0.5f);
                        float d[3];
                        switch (face)
                        {
                        case 0: d[0] = 1; d[1] = -t2; d[2] = -s2; break;
                        case 1: d[0] = -1; d[1] = -t2; d[2] = s2; break;
                        case 2: d[0] = s2; d[1] = 1; d[2] = t2; break;
                        case 3: d[0] = s2; d[1] = -1; d[2] = -t2; break;
                        case 4: d[0] = s2; d[1] = -t2; d[2] = 1; break;
                        default: d[0] = -s2; d[1] = -t2; d[2] = -1; break;
                        }
                        f = SampleCube(b, d[0], d[1], d[2]);
                    }
                    else if (dim == 2) f = V4{};
                    else
                    {
                        float u = tc[0] + ox * b.invW, v = dim == 0 ? 0.5f : tc[1] + oy * b.invH;
                        float tu = u * float(b.tex->width), tv = v * float(b.tex->height);
                        float bias = float(int32_t(Bits(w2, 2, 7) << 25) >> 25) / 32.0f;
                        float level = lod + bias;
                        if (recordUV) { recordUV->push_back(tu); recordUV->push_back(tv); }
                        if (nbX && nbY && fetchIndex * 2 + 1 < nbX->size() && fetchIndex * 2 + 1 < nbY->size())
                        {
                            float dux = (*nbX)[fetchIndex * 2] - tu, dvx = (*nbX)[fetchIndex * 2 + 1] - tv;
                            float duy = (*nbY)[fetchIndex * 2] - tu, dvy = (*nbY)[fetchIndex * 2 + 1] - tv;
                            float rho = std::max(std::sqrt(dux * dux + dvx * dvx), std::sqrt(duy * duy + dvy * dvy));
                            if (rho > 0 && std::isfinite(rho)) level += std::log2(rho);
                        }
                        fetchIndex++;
                        f = Sample2D(b, 0, u, v, std::max(level, 0.0f));
                        if (g_tracing)
                            LOGI("  tfetch slot %u uv %.5f %.5f lod %.2f (mips %zu) -> %.4f %.4f %.4f %.4f (tex %ux%u%s)", slot, u, v, level,
                                 b.tex->mips.size(), f[0], f[1], f[2], f[3], b.tex->width, b.tex->height, b.resolvedTex ? " resolved" : "");
                    }
                }
                else
                {
                    switch (op)
                    {
                    case 19: f = Make(sr[0] - 0.5f - std::floor(sr[0] - 0.5f), sr[1] - 0.5f - std::floor(sr[1] - 0.5f), 0, 0); break;
                    case 24: lod = sr[0]; dstSwz = 0xFFF; break;
                    case 17: case 18: break;
                    default: dstSwz = 0xFFF; break;
                    }
                }
                for (int c = 0; c < 4; c++)
                {
                    uint32_t sel = (dstSwz >> (3 * c)) & 7;
                    if (sel == 7 || sel == 6) continue;
                    r[dstIdx][c] = sel < 4 ? f[sel] : sel == 4 ? 0.0f : 1.0f;
                }
            }

            void ExecBody(uint32_t address, uint32_t cnt, uint32_t seq)
            {
                const auto& w = sh->words;
                for (uint32_t i = 0; i < cnt && !killed; i++)
                {
                    size_t idx = size_t(address + i) * 3;
                    if (idx + 2 >= w.size()) return;
                    if ((seq >> (2 * i)) & 1) Fetch(w[idx], w[idx + 1], w[idx + 2]);
                    else Alu(w[idx], w[idx + 1], w[idx + 2]);
                }
            }

            void Run()
            {
                const auto& cf = sh->cf;
                int ld = -1, cd = -1;
                int lcount[4] = {}, lsave[4] = {}, cstack[4] = {};
                size_t pc = 0;
                for (int guard = 0; guard < 65536 && pc < cf.size() && !killed; guard++)
                {
                    uint64_t c = cf[pc];
                    uint32_t op = Bits(c, 44, 4);
                    bool cond = Bits(c, 42, 1);
                    size_t next = pc + 1;
                    if (IsExec(op))
                    {
                        bool run = true;
                        if (op == kCondExec || op == kCondExecEnd) run = BoolConst(Bits(c, 34, 8)) == cond;
                        else if (op == kCondExecPred || op == kCondExecPredEnd || op == kCondExecPredClean || op == kCondExecPredCleanEnd) run = p0 == cond;
                        if (run) ExecBody(Bits(c, 0, 12), Bits(c, 12, 3), Bits(c, 16, 12));
                        if (IsEnd(op)) return;
                    }
                    else if (op == kLoopStart)
                    {
                        uint32_t lc = k->loopRegs[Bits(c, 16, 5)];
                        ld = std::min(ld + 1, 3);
                        lcount[ld] = int(lc & 0xFF);
                        lsave[ld] = aL;
                        if (!Bits(c, 13, 1)) aL = int((lc >> 8) & 0xFF);
                        if (lcount[ld] <= 0) { aL = lsave[ld]; ld = std::max(ld - 1, -1); next = Bits(c, 0, 13); }
                    }
                    else if (op == kLoopEnd)
                    {
                        if (ld < 0) { pc = next; continue; }
                        uint32_t lc = k->loopRegs[Bits(c, 16, 5)];
                        lcount[ld] -= 1;
                        aL += int32_t((lc << 8) & 0xFF000000u) >> 24;
                        bool brk = Bits(c, 21, 1) && p0 == cond;
                        if (lcount[ld] > 0 && !brk) next = Bits(c, 0, 13);
                        else { aL = lsave[ld]; ld = std::max(ld - 1, -1); }
                    }
                    else if (op == kCondCall || op == kCondJmp)
                    {
                        bool taken = Bits(c, 13, 1) ? true : Bits(c, 14, 1) ? p0 == cond : BoolConst(Bits(c, 34, 8)) == cond;
                        if (taken)
                        {
                            if (op == kCondCall) { cd = std::min(cd + 1, 3); cstack[cd] = int(pc + 1); }
                            next = Bits(c, 0, 13);
                        }
                    }
                    else if (op == kReturn)
                    {
                        if (cd >= 0) { next = size_t(cstack[cd]); cd--; }
                        else return;
                    }
                    pc = next;
                }
            }
        };

        // ------------------------------------------------------------------ draws

        struct VOut
        {
            float pos[4];       // clip space after the ndc transform
            V4 o[16];
        };

        struct Viewport { float x, y, w, h, minZ, maxZ; };

        struct DrawSetup
        {
            const ShaderEntry* vs;
            const ShaderEntry* ps;
            DrawConsts vk, pk;
            RenderTarget* rts[4] = {};
            uint32_t rtCount = 0;
            RenderTarget* ds = nullptr;
            Viewport vp;
            int scL, scT, scR, scB;
            uint32_t blend[4];
            uint32_t colorMask;
            uint32_t depthCtl;
            float blendFactor[4];
            int cull;              // 0 none, 1 front, 2 back
            bool frontCcw;
            uint32_t paramGen;
            bool usesMips = false;
            bool depthOnly;
        };

        float BlendFactor(uint32_t f, int c, const float* src, const float* dst, const float* constant, bool alphaChannel)
        {
            switch (f)
            {
            case 0: return 0;
            case 1: return 1;
            case 4: return alphaChannel ? src[3] : src[c];
            case 5: return 1 - (alphaChannel ? src[3] : src[c]);
            case 6: return src[3];
            case 7: return 1 - src[3];
            case 8: return alphaChannel ? dst[3] : dst[c];
            case 9: return 1 - (alphaChannel ? dst[3] : dst[c]);
            case 10: return dst[3];
            case 11: return 1 - dst[3];
            case 12: case 14: return constant[c];
            case 13: case 15: return 1 - constant[c];
            case 16: return c == 3 ? 1.0f : std::min(src[3], 1 - dst[3]);
            default: return 1;
            }
        }

        float BlendOpApply(uint32_t op, float s, float d)
        {
            switch (op)
            {
            case 1: return s - d;
            case 2: return std::min(s, d);
            case 3: return std::max(s, d);
            case 4: return d - s;
            default: return s + d;
            }
        }

        bool DepthPass(uint32_t func, float z, float stored)
        {
            switch (func)
            {
            case 0: return false;
            case 1: return z < stored;
            case 2: return z == stored;
            case 3: return z <= stored;
            case 4: return z > stored;
            case 5: return z != stored;
            case 6: return z >= stored;
            default: return true;
            }
        }

        // Rasterises one triangle (clip space vertices).
        void Triangle(DrawSetup& d, const VOut& a, const VOut& b, const VOut& c, bool cullable)
        {
            State& s = S();
            const VOut* v[3] = { &a, &b, &c };
            float sx[3], sy[3], sz[3], iw[3];
            for (int i = 0; i < 3; i++)
            {
                float w = v[i]->pos[3];
                iw[i] = 1.0f / w;
                float nx = v[i]->pos[0] * iw[i], ny = v[i]->pos[1] * iw[i], nz = v[i]->pos[2] * iw[i];
                sx[i] = d.vp.x + (nx * 0.5f + 0.5f) * d.vp.w;
                sy[i] = d.vp.y + (0.5f - ny * 0.5f) * d.vp.h;
                sz[i] = d.vp.minZ + nz * (d.vp.maxZ - d.vp.minZ);
            }
            float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            g_triIn++;
            if (area == 0 || !std::isfinite(area)) { g_triCulled++; return; }
            bool front = d.frontCcw ? area < 0 : area > 0;
            if (cullable && ((d.cull == 1 && front) || (d.cull == 2 && !front))) { g_triCulled++; return; }

            int minX = std::max(d.scL, int(std::floor(std::min({ sx[0], sx[1], sx[2] }))));
            int maxX = std::min(d.scR - 1, int(std::ceil(std::max({ sx[0], sx[1], sx[2] }))));
            int minY = std::max(d.scT, int(std::floor(std::min({ sy[0], sy[1], sy[2] }))));
            int maxY = std::min(d.scB - 1, int(std::ceil(std::max({ sy[0], sy[1], sy[2] }))));
            if (minX > maxX || minY > maxY) { g_triOff++; return; }

            // edge functions oriented so that inside is positive
            float sign = area > 0 ? 1.0f : -1.0f;
            auto edge = [&](int i, int j, float px, float py) {
                return sign * ((sx[j] - sx[i]) * (py - sy[i]) - (sy[j] - sy[i]) * (px - sx[i]));
            };
            auto topLeft = [&](int i, int j) {
                float dx = (sx[j] - sx[i]) * sign, dy = (sy[j] - sy[i]) * sign;
                return (dy == 0 && dx > 0) || dy < 0;
            };
            bool tl[3] = { topLeft(1, 2), topLeft(2, 0), topLeft(0, 1) };
            float invArea = 1.0f / (area * sign);

            Invocation inv;
            inv.sh = d.ps;
            inv.k = &d.pk;
            inv.pixel = true;
            for (int y = minY; y <= maxY; y++)
            {
                for (int x = minX; x <= maxX; x++)
                {
                    float px = x + 0.5f, py = y + 0.5f;
                    float e0 = edge(1, 2, px, py), e1 = edge(2, 0, px, py), e2 = edge(0, 1, px, py);
                    if (e0 < 0 || e1 < 0 || e2 < 0) continue;
                    if ((e0 == 0 && !tl[0]) || (e1 == 0 && !tl[1]) || (e2 == 0 && !tl[2])) continue;
                    float l0 = e0 * invArea, l1 = e1 * invArea, l2 = e2 * invArea;
                    float z = l0 * sz[0] + l1 * sz[1] + l2 * sz[2];
                    z = std::clamp(z, d.vp.minZ, d.vp.maxZ);
                    // early depth test unless the shader writes depth or kills
                    bool late = d.ps->info.writesDepth || d.ps->info.usesKill;
                    float* dp = d.ds ? &d.ds->data[size_t(y) * d.ds->width + x] : nullptr;
                    bool depthEnabled = dp && (d.depthCtl & 2);
                    uint32_t func = (d.depthCtl >> 4) & 7;
                    if (depthEnabled && !late && !DepthPass(func, z, *dp)) { g_depthFail++; continue; }

                    auto setup = [&](Invocation& v, float qx, float qy, int ix, int iy) {
                        float f0 = edge(1, 2, qx, qy) * invArea, f1 = edge(2, 0, qx, qy) * invArea, f2 = edge(0, 1, qx, qy) * invArea;
                        float q0 = f0 * iw[0], q1 = f1 * iw[1], q2 = f2 * iw[2];
                        float qw = 1.0f / (q0 + q1 + q2);
                        q0 *= qw; q1 *= qw; q2 *= qw;
                        for (int i = 0; i < 64; i++) v.r[i] = V4{};
                        v.p0 = false; v.a0 = 0; v.aL = 0; v.ps = 0; v.lod = 0; v.killed = false; v.haveFull = false; v.fetchIndex = 0;
                        for (int i = 0; i < 4; i++) v.oc[i] = V4{};
                        v.odepth = z;
                        for (int i = 0; i < 16; i++)
                            for (int cc = 0; cc < 4; cc++) v.r[i][cc] = a.o[i][cc] * q0 + b.o[i][cc] * q1 + c.o[i][cc] * q2;
                        if (d.paramGen < 64) v.r[d.paramGen] = Make(front ? float(ix) : -float(ix), float(iy), 0, 0);
                    };
                    std::vector<float> uvX, uvY;
                    inv.nbX = inv.nbY = nullptr;
                    if (d.usesMips)
                    {
                        Invocation nb;
                        nb.sh = d.ps; nb.k = &d.pk; nb.pixel = true;
                        setup(nb, px + 1, py, x + 1, y); nb.recordUV = &uvX; nb.Run();
                        setup(nb, px, py + 1, x, y + 1); nb.recordUV = &uvY; nb.Run();
                        inv.nbX = &uvX; inv.nbY = &uvY;
                    }
                    setup(inv, px, py, x, y);
                    g_tracing = (x == g_traceX && y == g_traceY);
                    if (g_tracing)
                    {
                        LOGI("Trace pixel %d,%d: draw %u PS %zu instr, z %.6f, interp0 %.4f %.4f %.4f %.4f interp1 %.4f %.4f %.4f %.4f", x, y, s.draws,
                             d.ps->words.size() / 3, z, inv.r[0][0], inv.r[0][1], inv.r[0][2], inv.r[0][3], inv.r[1][0], inv.r[1][1], inv.r[1][2], inv.r[1][3]);
                        LOGI("  triangle o0: (%g %g) (%g %g) (%g %g)  bary %.3f %.3f %.3f  paramGen %u", a.o[0][0], a.o[0][1], b.o[0][0], b.o[0][1],
                             c.o[0][0], c.o[0][1], l0, l1, l2, d.paramGen);
                        for (int ti = 0; ti < 32; ti++)
                            if (d.pk.tex[ti].tex)
                            {
                                uint32_t f6[6];
                                for (int k = 0; k < 6; k++) f6[k] = Reg(SHADER_CONSTANT_FETCH_00_0 + ti * 6 + k);
                                TextureInfo ti2 = ParseTextureFetch(f6);
                                LOGI("  slot %d: %08X %ux%u fmt %u tiled %d mips %u-%u mipaddr %08X packed %d", ti, ti2.baseAddress, ti2.width, ti2.height,
                                     ti2.format, ti2.tiled, ti2.mipMinLevel, ti2.mipMaxLevel, ti2.mipAddress, ti2.packedMips);
                            }
                    }
                    inv.Run();
                    if (g_tracing)
                        LOGI("  -> killed %d color %.4f %.4f %.4f %.4f", inv.killed, inv.oc[0][0], inv.oc[0][1], inv.oc[0][2], inv.oc[0][3]);
                    g_tracing = false;
                    if (inv.killed) continue;
                    float zz = d.ps->info.writesDepth ? Sat(inv.odepth) : z;
                    if (depthEnabled && late && !DepthPass(func, zz, *dp)) continue;
                    if (dp && (d.depthCtl & 4) && (d.depthCtl & 2)) *dp = zz;
                    s.pixels++;
                    for (uint32_t i = 0; i < d.rtCount; i++)
                    {
                        RenderTarget* rt = d.rts[i];
                        uint32_t mask = (d.colorMask >> (4 * i)) & 15;
                        if (!mask) continue;
                        float* p = &rt->data[(size_t(y) * rt->width + x) * 4];
                        float src[4];
                        for (int cc = 0; cc < 4; cc++) src[cc] = IsUnorm(rt->kind) ? Sat(inv.oc[i][cc]) : inv.oc[i][cc];
                        uint32_t bc = d.blend[i];
                        bool blendOn = !((bc & 31) == 1 && ((bc >> 8) & 31) == 0 && ((bc >> 5) & 7) == 0 &&
                                         ((bc >> 16) & 31) == 1 && ((bc >> 24) & 31) == 0 && ((bc >> 21) & 7) == 0);
                        float out[4];
                        for (int cc = 0; cc < 4; cc++)
                        {
                            if (!blendOn) { out[cc] = src[cc]; continue; }
                            bool alpha = cc == 3;
                            uint32_t sf = alpha ? (bc >> 16) & 31 : bc & 31, df = alpha ? (bc >> 24) & 31 : (bc >> 8) & 31;
                            uint32_t op = alpha ? (bc >> 21) & 7 : (bc >> 5) & 7;
                            float fs = BlendFactor(sf, cc, src, p, d.blendFactor, alpha), fd = BlendFactor(df, cc, src, p, d.blendFactor, alpha);
                            out[cc] = BlendOpApply(op, src[cc] * fs, p[cc] * fd);
                        }
                        float stored[4];
                        StoreColor(rt->kind, stored, out);
                        for (int cc = 0; cc < 4; cc++) if (mask & (1 << cc)) p[cc] = stored[cc];
                    }
                }
            }
        }

        // Clips against 0 <= z <= w (D3D) and w > 0, then rasterises the polygon as a fan.
        void ClipAndDraw(DrawSetup& d, const VOut& a, const VOut& b, const VOut& c, bool cullable)
        {
            std::vector<VOut> poly = { a, b, c };
            auto clip = [&](auto dist) {
                std::vector<VOut> out;
                for (size_t i = 0; i < poly.size(); i++)
                {
                    const VOut& p = poly[i];
                    const VOut& q = poly[(i + 1) % poly.size()];
                    float dp = dist(p), dq = dist(q);
                    if (dp >= 0) out.push_back(p);
                    if ((dp >= 0) != (dq >= 0))
                    {
                        float t = dp / (dp - dq);
                        VOut m;
                        for (int k = 0; k < 4; k++) m.pos[k] = p.pos[k] + (q.pos[k] - p.pos[k]) * t;
                        for (int k = 0; k < 16; k++)
                            for (int cc = 0; cc < 4; cc++) m.o[k][cc] = p.o[k][cc] + (q.o[k][cc] - p.o[k][cc]) * t;
                        out.push_back(m);
                    }
                }
                poly.swap(out);
            };
            clip([](const VOut& v) { return v.pos[3] - 1e-6f; });
            if (poly.size() >= 3) clip([](const VOut& v) { return v.pos[2]; });
            if (poly.size() >= 3) clip([](const VOut& v) { return v.pos[3] - v.pos[2]; });
            for (size_t i = 2; i < poly.size(); i++) Triangle(d, poly[0], poly[i - 1], poly[i], cullable);
        }

        const ShaderEntry* Shader(uint64_t h)
        {
            State& s = S();
            auto it = s.shaders.find(h);
            return it == s.shaders.end() ? nullptr : &it->second;
        }

        void LoadConsts(DrawConsts& k, bool pixel, const ShaderEntry& sh)
        {
            for (uint32_t i = 0; i < 1024; i++) k.c[i] = RegF(SHADER_CONSTANT_000_X + (pixel ? 1024 : 0) + i);
            for (uint32_t i = 0; i < 8; i++) k.boolRegs[i] = Reg(SHADER_CONSTANT_BOOL_000_031 + i);
            for (uint32_t i = 0; i < 32; i++) k.loopRegs[i] = Reg(SHADER_CONSTANT_LOOP_00 + i);
            for (auto& tf : sh.info.textures)
            {
                Binding b;
                b.tex = GetTexture(tf.slot, tf.dimension, b);
                k.tex[tf.slot] = b;
            }
        }

        void Resolve()
        {
            State& s = S();
            uint32_t copyControl = Reg(RB_COPY_CONTROL);
            uint32_t src = copyControl & 7;
            uint32_t surface = Reg(RB_SURFACE_INFO);
            uint32_t pitch = surface & 0x3FFF;
            uint32_t destBase = Reg(RB_COPY_DEST_BASE) & 0x1FFFFFFF;
            uint32_t destPitch = Reg(RB_COPY_DEST_PITCH);
            uint32_t dw = destPitch & 0x3FFF, dh = (destPitch >> 16) & 0x3FFF;
            uint32_t colorInfo = Reg(src == 0 ? RB_COLOR_INFO : src == 1 ? RB_COLOR1_INFO : src == 2 ? RB_COLOR2_INFO : RB_COLOR3_INFO);
            uint32_t copyCommand = (copyControl >> 20) & 3;
            // destination size is given in blocks for block formats (the game copies depth as k_DXT4_5
            // sized 320x180 for a 1280x720 surface)
            uint32_t destFormat = (Reg(RB_COPY_DEST_INFO) >> 7) & 0x3F;
            if (BlockSize(destFormat) == 4) { dw *= 4; dh *= 4; }
            if (src == 4 && copyCommand != 3 && dw && dh)
            {
                // depth copy: depth in x (the post passes read it as a texture)
                uint32_t depthInfo = Reg(RB_DEPTH_INFO);
                RenderTarget* ds = GetTarget(depthInfo & 0xFFF, 0, std::max(pitch, dw), std::max<uint32_t>(dh, 16), true);
                Texture& out = s.resolved[destBase];
                out.width = dw;
                out.height = dh;
                out.faces = 1;
                out.swizzle = 0x688;
                out.texels.assign(size_t(dw) * dh * 4, 0.0f);
                for (uint32_t y = 0; y < std::min(dh, ds->height); y++)
                    for (uint32_t x = 0; x < std::min(dw, ds->width); x++)
                    {
                        float* p = &out.texels[(size_t(y) * dw + x) * 4];
                        p[0] = ds->data[size_t(y) * ds->width + x];
                        p[3] = 1.0f;
                    }
                char name[96];
                snprintf(name, sizeof(name), "f%d_r%03u_%08X_%ux%u_depth.png", s.frameIndex, s.resolves, destBase, dw, dh);
                SaveImage(name, out.texels.data(), dw, dw, dh);
                s.resolves++;
            }
            if (src < 4 && copyCommand != 3 && dw && dh)
            {
                RenderTarget* rt = GetTarget(colorInfo & 0xFFF, (colorInfo >> 16) & 15, std::max(pitch, dw), std::max<uint32_t>(dh, 16), false);
                Texture& out = s.resolved[destBase];
                out.width = dw;
                out.height = dh;
                out.faces = 1;
                out.swizzle = 0x688;
                out.texels.assign(size_t(dw) * dh * 4, 0.0f);
                for (uint32_t y = 0; y < std::min(dh, rt->height); y++)
                    memcpy(&out.texels[size_t(y) * dw * 4], &rt->data[size_t(y) * rt->width * 4], size_t(std::min(dw, rt->width)) * 16);
                s.lastColor = rt;
                // The CPU reads some resolves back: write 32-bit texels into guest memory in the tiled
                // layout the copy engine produces. Not for block-format destinations (k_DXT4_5 virtual
                // texture feedback): the 32-bit write of dw x dh texels overran the 32 KB buffer into
                // the page table behind it.
                uint32_t destInfo = Reg(RB_COPY_DEST_INFO);
                uint32_t endian = destInfo & 7;
                uint32_t pitchTexels = (dw + 31) & ~31u;
                if (BlockSize(destFormat) == 1)
                for (uint32_t y = 0; y < dh; y++)
                    for (uint32_t x = 0; x < dw; x++)
                    {
                        const float* p = &out.texels[(size_t(y) * dw + x) * 4];
                        uint32_t v = 0;
                        for (int c = 0; c < 4; c++) v |= uint32_t(std::lround(Sat(p[c]) * 255.0f)) << (8 * c);
                        uint8_t b[4];
                        memcpy(b, &v, 4);
                        SwapBlock(b, 4, endian == 0 ? 0 : endian);
                        uint32_t off = TiledOffset2D(x, y, pitchTexels, 4) * 4;
                        if (uint8_t* m = const_cast<uint8_t*>(Physical(destBase + off, 4))) memcpy(m, b, 4);
                    }
                char name[96];
                snprintf(name, sizeof(name), "f%d_r%03u_%08X_%ux%u.png", s.frameIndex, s.resolves, destBase, dw, dh);
                SaveImage(name, out.texels.data(), dw, dw, dh);
                s.resolves++;
            }
            if (copyControl & (1 << 8))
            {
                RenderTarget* rt = GetTarget(colorInfo & 0xFFF, (colorInfo >> 16) & 15, std::max<uint32_t>(pitch, 16), 720, false);
                uint32_t c = Reg(RB_COLOR_CLEAR);
                float color[4] = { ((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, (c >> 24) / 255.0f };
                float st[4];
                StoreColor(rt->kind, st, color);
                for (size_t i = 0; i < rt->data.size(); i += 4) memcpy(&rt->data[i], st, 16);
            }
            if (copyControl & (1 << 9))
            {
                uint32_t depthInfo = Reg(RB_DEPTH_INFO);
                RenderTarget* ds = GetTarget(depthInfo & 0xFFF, 0, std::max<uint32_t>(pitch, 16), 720, true);
                float z = float(Reg(RB_DEPTH_CLEAR) >> 8) / 16777215.0f;
                std::fill(ds->data.begin(), ds->data.end(), z);
            }
        }

        void Draw(uint32_t opcode, const uint32_t* dpk, uint32_t count)
        {
            State& s = S();
            uint32_t initiator = opcode == 0x22 ? (count > 1 ? dpk[1] : 0) : dpk[0];
            uint32_t prim = initiator & 0x3F;
            uint32_t source = (initiator >> 6) & 3;
            bool index32 = (initiator >> 11) & 1;
            uint32_t numIndices = initiator >> 16;
            uint32_t mode = Reg(RB_MODECONTROL) & 7;
            if (mode == 6) { Resolve(); return; }
            if (mode == 0 || numIndices == 0) return;
            const ShaderEntry* vs = Shader(s.activeVs);
            const ShaderEntry* ps = Shader(s.activePs);
            if (!vs || !ps) { s.skipped++; return; }
            if (prim != kTriangleList && prim != kTriangleStrip && prim != kTriangleFan && prim != kRectangleList && prim != kQuadList)
            {
                s.skipped++;
                return;
            }
            auto d = std::make_unique<DrawSetup>();
            d->vs = vs;
            d->ps = ps;

            uint32_t surface = Reg(RB_SURFACE_INFO);
            uint32_t msaa = (surface >> 16) & 3;
            uint32_t msx = msaa == 2 ? 2 : 1, msy = msaa >= 1 ? 2 : 1;
            uint32_t pitch = std::max<uint32_t>((surface & 0x3FFF) * msx, 16);
            uint32_t br = Reg(PA_SC_WINDOW_SCISSOR_BR);
            uint32_t height = std::min<uint32_t>(std::max<uint32_t>(((br >> 16) & 0x7FFF) * msy, 16), 4096);
            uint32_t psMask = ps->info.colorTargetMask ? ps->info.colorTargetMask : 1;
            d->depthOnly = mode == 5;
            if (mode == 5) psMask = 0;
            for (uint32_t i = 0; i < 4; i++)
            {
                if (!(psMask & (1u << i))) break;
                uint32_t info = Reg(i == 0 ? RB_COLOR_INFO : RB_COLOR1_INFO + (i - 1));
                d->rts[i] = GetTarget(info & 0xFFF, (info >> 16) & 15, pitch, height, false);
                d->rtCount = i + 1;
            }
            uint32_t depthInfo = Reg(RB_DEPTH_INFO);
            d->depthCtl = Reg(RB_DEPTHCONTROL);
            if ((d->depthCtl & 6) != 0) d->ds = GetTarget(depthInfo & 0xFFF, 0, pitch, height, true);
            if (d->rtCount) s.lastColor = d->rts[0];

            // viewport (same mapping as the D3D12 renderer)
            uint32_t vte = Reg(PA_CL_VTE_CNTL);
            float xs = (vte & 1) ? RegF(PA_CL_VPORT_XSCALE) : 1.0f, xo = (vte & 2) ? RegF(PA_CL_VPORT_XOFFSET) : 0.0f;
            float ys = (vte & 4) ? RegF(PA_CL_VPORT_YSCALE) : 1.0f, yo = (vte & 8) ? RegF(PA_CL_VPORT_YOFFSET) : 0.0f;
            float zs = (vte & 16) ? RegF(PA_CL_VPORT_ZSCALE) : 1.0f, zo = (vte & 32) ? RegF(PA_CL_VPORT_ZOFFSET) : 0.0f;
            uint32_t windowOffset = Reg(PA_SC_WINDOW_OFFSET);
            float wox = float(int32_t(windowOffset << 17) >> 17) * msx, woy = float(int32_t(windowOffset << 1) >> 17) * msy;
            float rtW = float(d->rtCount ? d->rts[0]->width : pitch), rtH = float(d->rtCount ? d->rts[0]->height : height);
            if (!d->rtCount && d->ds) { rtW = float(d->ds->width); rtH = float(d->ds->height); }
            float ndcScale[3] = { 1, 1, 1 }, ndcOffset[3] = { 0, 0, 0 };
            d->vp = { 0, 0, rtW, rtH, 0, 1 };
            bool screenSpace = (vte & (1 << 8)) != 0;
            if (screenSpace || !(vte & 3))
            {
                if (screenSpace)
                {
                    ndcScale[0] = 2.0f * msx / rtW; ndcOffset[0] = -1.0f + 2.0f * wox / rtW;
                    ndcScale[1] = -2.0f * msy / rtH; ndcOffset[1] = 1.0f - 2.0f * woy / rtH;
                }
            }
            else
            {
                d->vp.x = (xo - std::fabs(xs)) * msx + wox;
                d->vp.w = 2.0f * std::fabs(xs) * msx;
                d->vp.y = (yo - std::fabs(ys)) * msy + woy;
                d->vp.h = 2.0f * std::fabs(ys) * msy;
                ndcScale[0] = xs < 0 ? -1.0f : 1.0f;
                ndcScale[1] = ys < 0 ? 1.0f : -1.0f;
            }
            if (zs < 0.0f) { ndcScale[2] = -1.0f; ndcOffset[2] = 1.0f; }   // reversed depth (see renderer_d3d12.cpp)
            d->vp.minZ = std::clamp(zo, 0.0f, 1.0f);
            d->vp.maxZ = std::clamp(zo + zs, 0.0f, 1.0f);
            if (d->vp.maxZ < d->vp.minZ) std::swap(d->vp.minZ, d->vp.maxZ);
            if (d->vp.w < 1 || d->vp.h < 1) { s.skipped++; return; }
            uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL);
            d->scL = int((tl & 0x7FFF) * msx); d->scT = int(((tl >> 16) & 0x7FFF) * msy);
            d->scR = int((br & 0x7FFF) * msx); d->scB = int(((br >> 16) & 0x7FFF) * msy);
            if (d->scR <= d->scL || d->scB <= d->scT) { d->scL = 0; d->scT = 0; d->scR = int(rtW); d->scB = int(rtH); }
            // clamp to every bound target
            for (uint32_t i = 0; i < d->rtCount; i++) { d->scR = std::min(d->scR, int(d->rts[i]->width)); d->scB = std::min(d->scB, int(d->rts[i]->height)); }
            if (d->ds) { d->scR = std::min(d->scR, int(d->ds->width)); d->scB = std::min(d->scB, int(d->ds->height)); }
            d->scR = std::min(d->scR, int(d->vp.x + d->vp.w + 0.5f));
            d->scB = std::min(d->scB, int(d->vp.y + d->vp.h + 0.5f));
            d->scL = std::max(d->scL, int(d->vp.x));
            d->scT = std::max(d->scT, int(d->vp.y));

            for (int i = 0; i < 4; i++) d->blend[i] = Reg(i == 0 ? RB_BLENDCONTROL0 : RB_BLENDCONTROL1 + (i - 1));
            d->colorMask = Reg(RB_COLOR_MASK);
            d->blendFactor[0] = RegF(RB_BLEND_RED); d->blendFactor[1] = RegF(RB_BLEND_GREEN);
            d->blendFactor[2] = RegF(RB_BLEND_BLUE); d->blendFactor[3] = RegF(RB_BLEND_ALPHA);
            uint32_t scMode = Reg(PA_SU_SC_MODE_CNTL);
            d->cull = (scMode & 1) ? 1 : (scMode & 2) ? 2 : 0;
            d->frontCcw = (scMode & 4) != 0;
            uint32_t misc = Reg(SQ_CONTEXT_MISC);
            d->paramGen = (Reg(SQ_PROGRAM_CNTL) & (1u << 18)) ? ((misc >> 8) & 0xFF) : 0xFFFFFFFF;
            LoadConsts(d->vk, false, *vs);
            LoadConsts(d->pk, true, *ps);
            for (auto& b : d->pk.tex) if (b.tex && !b.tex->mips.empty()) d->usesMips = true;

            // indices
            std::vector<uint32_t> idx;
            if (source == 0 && opcode == 0x22 && count >= 4)
            {
                uint32_t base = dpk[2], endian = dpk[3] >> 30;
                for (uint32_t i = 0; i < numIndices; i++)
                {
                    const uint8_t* p = Physical((base & ~1u) + i * (index32 ? 4 : 2), index32 ? 4 : 2);
                    if (!p) { idx.push_back(0); continue; }
                    if (index32) { uint32_t v; memcpy(&v, p, 4); idx.push_back(Swap32(v, endian)); }
                    else { uint16_t v; memcpy(&v, p, 2); idx.push_back((endian == 1 || endian == 2) ? uint16_t((v >> 8) | (v << 8)) : v); }
                }
            }
            else if (source == 1)
            {
                uint32_t first = opcode == 0x22 ? 2 : 1;
                for (uint32_t i = 0; i < numIndices; i++)
                {
                    uint32_t wi = first + (index32 ? i : i / 2);
                    uint32_t w = wi < count ? dpk[wi] : 0;
                    idx.push_back(index32 ? w : ((i & 1) ? (w >> 16) : (w & 0xFFFF)));
                }
            }
            else
                for (uint32_t i = 0; i < numIndices; i++) idx.push_back(i);

            // vertex shading (each index once)
            uint32_t indexOffset = Reg(VGT_INDX_OFFSET);
            std::unordered_map<uint32_t, VOut> cache;
            auto vertex = [&](uint32_t i) -> const VOut& {
                auto it = cache.find(i);
                if (it != cache.end()) return it->second;
                Invocation inv;
                inv.sh = vs;
                inv.k = &d->vk;
                inv.opos = Make(0, 0, 0, 1);
                inv.r[0][0] = float(i + indexOffset);
                // WOLF_SOFT_VTRACE=<draw>, or WOLF_SOFT_VTRACE_PSN=<n>: first draw whose pixel shader has n instructions
                static const int tracePsn = getenv("WOLF_SOFT_VTRACE_PSN") ? atoi(getenv("WOLF_SOFT_VTRACE_PSN")) : -1;
                if (tracePsn > 0 && g_vtraceDraw < 0 && int(d->ps->words.size() / 3) == tracePsn && s.frameIndex == s.framesWanted - 1)
                { g_vtraceDraw = int(s.draws + 1); g_vtraceLeft = 2; }
                bool trace = int(s.draws + 1) == g_vtraceDraw && g_vtraceLeft > 0 && s.frameIndex == s.framesWanted - 1;
                if (!trace && g_vtraceLeft > 0 && int(s.draws + 1) == g_vtraceDraw) trace = false;
                int saved = g_vtraceLeft;
                if (!trace) g_vtraceLeft = 0;
                else LOGI("VS trace draw %u index %u (+offset %u)", s.draws + 1, i, indexOffset);
                inv.Run();
                if (trace)
                {
                    LOGI("  -> opos %g %g %g %g o0 %g %g %g %g o1 %g %g %g %g o2 %g %g %g %g", inv.opos[0], inv.opos[1], inv.opos[2], inv.opos[3],
                         inv.o[0][0], inv.o[0][1], inv.o[0][2], inv.o[0][3], inv.o[1][0], inv.o[1][1], inv.o[1][2], inv.o[1][3],
                         inv.o[2][0], inv.o[2][1], inv.o[2][2], inv.o[2][3]);
                    for (int ci = 0; ci < 8; ci++)
                    {
                        const float* cc = &d->vk.c[ci * 4];
                        LOGI("  c%d %g %g %g %g", ci, cc[0], cc[1], cc[2], cc[3]);
                    }
                    g_vtraceLeft = saved - 1;
                }
                else g_vtraceLeft = saved;
                VOut o;
                for (int k = 0; k < 16; k++) o.o[k] = inv.o[k];
                float w = inv.opos[3];
                for (int k = 0; k < 3; k++) o.pos[k] = inv.opos[k] * ndcScale[k] + ndcOffset[k] * w;
                o.pos[3] = w;
                return cache.emplace(i, o).first->second;
            };

            g_triIn = g_triCulled = g_triOff = g_depthFail = 0;
            uint32_t pixelsBefore = s.pixels;
            auto tri = [&](uint32_t a, uint32_t b, uint32_t c, bool cullable) {
                VOut va = vertex(a), vb = vertex(b), vc = vertex(c);
                ClipAndDraw(*d, va, vb, vc, cullable);
            };
            switch (prim)
            {
            case kTriangleList:
                for (size_t i = 0; i + 2 < idx.size(); i += 3) tri(idx[i], idx[i + 1], idx[i + 2], true);
                break;
            case kTriangleStrip:
                for (size_t i = 0; i + 2 < idx.size(); i++)
                {
                    if (idx[i] == 0xFFFF || idx[i + 1] == 0xFFFF || idx[i + 2] == 0xFFFF) continue;
                    if (i & 1) tri(idx[i + 1], idx[i], idx[i + 2], true);
                    else tri(idx[i], idx[i + 1], idx[i + 2], true);
                }
                break;
            case kTriangleFan:
                for (size_t i = 2; i < idx.size(); i++) tri(idx[0], idx[i - 1], idx[i], true);
                break;
            case kQuadList:
                for (size_t i = 0; i + 3 < idx.size(); i += 4)
                {
                    tri(idx[i], idx[i + 1], idx[i + 2], true);
                    tri(idx[i], idx[i + 2], idx[i + 3], true);
                }
                break;
            case kRectangleList:
                for (size_t i = 0; i + 2 < idx.size(); i += 3)
                {
                    VOut v0 = vertex(idx[i]), v1 = vertex(idx[i + 1]), v2 = vertex(idx[i + 2]);
                    auto p2 = [](const VOut& v, int k) { return v.pos[k] / v.pos[3]; };
                    auto dist = [&](const VOut& a, const VOut& b) {
                        float dx = p2(a, 0) - p2(b, 0), dy = p2(a, 1) - p2(b, 1);
                        return dx * dx + dy * dy;
                    };
                    float d01 = dist(v0, v1), d02 = dist(v0, v2), d12 = dist(v1, v2);
                    VOut a = v0, b = v1, c = v2;
                    if (d01 > d02 && d01 > d12) { a = v2; b = v0; c = v1; }
                    else if (d02 > d01 && d02 > d12) { a = v1; b = v0; c = v2; }
                    VOut dd;
                    for (int k = 0; k < 4; k++) dd.pos[k] = b.pos[k] + c.pos[k] - a.pos[k];
                    for (int k = 0; k < 16; k++)
                        for (int cc = 0; cc < 4; cc++) dd.o[k][cc] = b.o[k][cc] + c.o[k][cc] - a.o[k][cc];
                    ClipAndDraw(*d, a, b, c, false);
                    ClipAndDraw(*d, b, c, dd, false);
                }
                break;
            }
            s.draws++;
            static const bool drawLog = getenv("WOLF_SOFT_DRAWLOG") != nullptr;
            if (drawLog && s.frameIndex == s.framesWanted - 1)
            {
                LOGI("draw %u m%u p%u n%u VS %016llX PS %016llX rt %u/%u ds %u: tris %u culled %u offscreen %u depthfail %u pixels %u vp %.0f %.0f %.0f %.0f z %.3f-%.3f sc %d %d %d %d cull %d",
                     s.draws, mode, prim, numIndices, (unsigned long long)s.activeVs, (unsigned long long)s.activePs,
                     d->rtCount ? (Reg(RB_COLOR_INFO) & 0xFFF) : 9999, d->rtCount ? d->rts[0]->width : 0, d->ds ? (depthInfo & 0xFFF) : 9999,
                     g_triIn, g_triCulled, g_triOff, g_depthFail, s.pixels - pixelsBefore, d->vp.x, d->vp.y, d->vp.w, d->vp.h, d->vp.minZ, d->vp.maxZ,
                     d->scL, d->scT, d->scR, d->scB, d->cull);
            }
        }
    }

    bool Enabled() { return S().startAt >= 0; }

    void OnShader(uint32_t type, const uint32_t* words, uint32_t count)
    {
        State& s = S();
        if (s.startAt < 0 || s.done) return;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < count; i++) { h ^= words[i]; h *= 1099511628211ull; }
        h ^= type;
        std::lock_guard g(s.lock);
        (type == 0 ? s.activeVs : s.activePs) = h;
        if (s.shaders.count(h)) return;
        ShaderEntry e;
        e.type = type;
        e.words.assign(words, words + count);
        e.cf = CollectCf(e.words);
        e.info = Translate(type == 0 ? ShaderStage::Vertex : ShaderStage::Pixel, words, count);
        s.shaders[h] = std::move(e);
    }

    void OnDraw(uint32_t opcode, const uint32_t* packet, uint32_t count)
    {
        State& s = S();
        if (!s.capturing) return;
        std::lock_guard g(s.lock);
        Draw(opcode, packet, count);
    }

    void OnPresent(uint32_t frontbuffer)
    {
        State& s = S();
        if (s.startAt < 0 || s.done) return;
        std::lock_guard g(s.lock);
        if (!s.capturing)
        {
            if (const char* t = getenv("WOLF_SOFT_PIXEL")) sscanf(t, "%d,%d", &g_traceX, &g_traceY);
            if (const char* t = getenv("WOLF_SOFT_VTRACE")) { g_vtraceDraw = atoi(t); g_vtraceLeft = 2; }
            double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s.start).count();
            if (t < s.startAt) return;
            s.capturing = s.framesWanted;
            s.outDir = PlatformExecutableDir() + "/softframe";
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::u8path(s.outDir), ec);
            LOGI("Software renderer: rendering %d frames to %s", s.framesWanted, s.outDir.c_str());
            if (const char* find = getenv("WOLF_FIND_DWORDS"))
            {
                // debugging: where in physical memory does this dword sequence live (big-endian)?
                std::vector<uint8_t> pat;
                for (const char* p = find; *p;)
                {
                    uint32_t v = uint32_t(strtoul(p, const_cast<char**>(&p), 16));
                    for (int i = 3; i >= 0; i--) pat.push_back(uint8_t(v >> (8 * i)));
                    if (*p == ',') p++;
                }
#ifdef __linux__
                // whole guest address space; unmapped pages are skipped (process_vm_readv fails on them)
                std::vector<uint8_t> chunk(0x10000 + 64);
                int hits = 0;
                for (uint64_t a = 0; pat.size() && a < 0x100000000ull && hits < 24; a += 0x10000)
                {
                    iovec local{ chunk.data(), 0x10000 }, remote{ g_base + a, 0x10000 };
                    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != 0x10000) continue;
                    if (a >= 0xC0000000ull && a < 0x100000000ull) continue;   // physical mirrors
                    for (size_t off = 0; off + pat.size() <= 0x10000; off += 4)
                        if (chunk[off] == pat[0] && memcmp(&chunk[off], pat.data(), pat.size()) == 0)
                        {
                            std::string ctx;
                            for (size_t i = off >= 24 ? off - 24 : 0; i < off + 32 && i + 4 <= 0x10000; i += 4)
                            {
                                char h[12];
                                snprintf(h, sizeof(h), "%02X%02X%02X%02X ", chunk[i], chunk[i + 1], chunk[i + 2], chunk[i + 3]);
                                ctx += h;
                            }
                            LOGI("Found at guest %08llX: %s", (unsigned long long)(a + off), ctx.c_str());
                            hits++;
                        }
                }
#endif
            }
            s.textures.clear();
            return;
        }
        // present: the resolved front buffer, else the last colour target (top-left 1280x720)
        auto it = s.resolved.find(frontbuffer & 0x1FFFFFFF);
        char name[64];
        snprintf(name, sizeof(name), "frame%d.png", s.frameIndex);
        if (it != s.resolved.end())
            SaveImage(name, it->second.texels.data(), it->second.width, std::min(it->second.width, 1280u), std::min(it->second.height, 720u));
        else if (s.lastColor)
            SaveImage(name, s.lastColor->data.data(), s.lastColor->width, std::min(s.lastColor->width, 1280u), std::min(s.lastColor->height, 720u));
        LOGI("Software renderer: frame %d done (%u draws, %u resolves, %u pixels, %u skipped)", s.frameIndex, s.draws, s.resolves, s.pixels, s.skipped);
        s.draws = s.resolves = s.pixels = s.skipped = 0;
        s.frameIndex++;
        s.textures.clear();          // pick up texture changes for the next frame
        if (--s.capturing == 0)
        {
            s.done = true;
            s.shaders.clear();
            s.targets.clear();
            s.resolved.clear();
        }
    }
}
