// Direct3D 12 backend: executes Xenos draws with translated shaders.
//
// First version, deliberately simple:
//  - one host render target per (EDRAM base, format), sized from the surface pitch
//  - guest physical memory is mirrored into a 512 MB buffer on demand (vertex fetches)
//  - textures: top mip level only, untiled and converted on the CPU, cached by address/format/size
//  - resolves copy the render target into a "resolved" texture keyed by the destination address;
//    VdSwap presents the texture resolved to the front buffer (or the last render target)
#if defined(_WIN32) || defined(WOLF_D3D12_CHECK)

#include "renderer_d3d12.h"
#include "gpu.h"
#include "xenos_regs.h"
#include "xenos_shader.h"
#include "texture_convert.h"
#include "overlay.h"
#include "../core/log.h"
#include "../core/guest.h"
#include "../core/memory.h"
#include "../core/platform.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#else
// Linux: the same code runs against the validating D3D12 stand-in (src/gpu/d3d12check)
#include "d3d12check/win_compat.h"
namespace wolf::d3d12check { void Summary(); }
#endif

#include <unordered_map>
#include <map>
#include <atomic>
#include <deque>
#include <functional>
#include <condition_variable>
#include <thread>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cmath>
#include <cerrno>
#include <cstdarg>
#include <chrono>

using Microsoft::WRL::ComPtr;
using namespace wolf::xenos;

#ifdef _WIN32
// Device Removed Extended Data (DRED): the MinGW headers only declare the settings interface, so
// the output structures are declared here (layout as in the Windows SDK d3d12.h).
namespace wolf::d3d12::dred
{
    struct BreadcrumbNode
    {
        const char* listNameA; const wchar_t* listNameW; const char* queueNameA; const wchar_t* queueNameW;
        void* list; void* queue; UINT32 count; const UINT32* lastValue; const UINT32* history; const BreadcrumbNode* next;
    };
    struct BreadcrumbsOutput { const BreadcrumbNode* head; };
    struct AllocationNode { const char* nameA; const wchar_t* nameW; UINT type; const AllocationNode* next; };
    struct PageFaultOutput { UINT64 va; const AllocationNode* existing; const AllocationNode* recentFreed; };
    struct IData : public IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE GetAutoBreadcrumbsOutput(BreadcrumbsOutput* out) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetPageFaultAllocationOutput(PageFaultOutput* out) = 0;
    };
    // 98931D33-5AE8-4791-AA3C-1A73A2934E71
    constexpr GUID kIID = { 0x98931d33, 0x5ae8, 0x4791, { 0xaa, 0x3c, 0x1a, 0x73, 0xa2, 0x93, 0x4e, 0x71 } };
    const char* OpName(UINT32 op)
    {
        static const char* names[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
                                       "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource",
                                       "ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier",
                                       "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission", "EndSubmission" };
        return op < sizeof(names) / sizeof(names[0]) ? names[op] : "?";
    }
}
#endif

namespace wolf::d3d12
{
    namespace
    {
        constexpr uint32_t kFrames = 2;
        constexpr uint32_t kViewDescriptorsPerFrame = 120000;
        constexpr uint32_t kSamplerTables = 32;     // tables of 32 samplers per frame
        constexpr uint64_t kUploadSize = 96ull << 20;
        constexpr uint64_t kReadbackSize = 8ull << 20;
        constexpr uint64_t kSharedSize = 512ull << 20;
        constexpr uint32_t kTableSize = 97;
        constexpr uint32_t kCpuViews = 262144;
        constexpr uint32_t kOverlayDescriptors = 64;  // behind the per-frame regions of the shader visible heap         // t0 shared memory, t1-32 2D, t33-64 3D, t65-96 cube

        struct float4 { float x, y, z, w; };

        // state: 0 compiling (on the worker), 1 ready, 2 failed
        struct Shader
        {
            std::atomic<int> state{ 0 };
            TranslatedShader info;
            ComPtr<ID3DBlob> blob;
            bool Ready() const { return state.load(std::memory_order_acquire) == 1; }
        };

        struct PsoEntry
        {
            std::atomic<int> state{ 0 };
            ComPtr<ID3D12PipelineState> pso;
        };

        // Background jobs (shader compilation, pipeline creation): with the D3D compiler a long
        // translated shader takes seconds, so draws that need it are skipped until it is ready
        // instead of stopping the whole game.
        struct Worker
        {
            std::mutex lock;
            std::condition_variable cv;
            std::deque<std::function<void()>> jobs;
            std::vector<std::thread> threads;
            bool stop = false;
            std::atomic<int> pending{ 0 };

            void Start(unsigned count)
            {
                for (unsigned i = 0; i < count; i++)
                    threads.emplace_back([this] {
                        for (;;)
                        {
                            std::function<void()> job;
                            {
                                std::unique_lock l(lock);
                                cv.wait(l, [this] { return stop || !jobs.empty(); });
                                if (stop) return;
                                job = std::move(jobs.front());
                                jobs.pop_front();
                            }
                            job();
                            pending--;
                        }
                    });
            }
            void Push(std::function<void()> job)
            {
                pending++;
                {
                    std::lock_guard l(lock);
                    jobs.push_back(std::move(job));
                }
                cv.notify_one();
            }
            void Stop()
            {
                {
                    std::lock_guard l(lock);
                    stop = true;
                    jobs.clear();
                }
                cv.notify_all();
                for (auto& th : threads) if (th.joinable()) th.join();
                threads.clear();
            }
        };

        struct RenderTarget
        {
            ComPtr<ID3D12Resource> res;
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
            D3D12_CPU_DESCRIPTOR_HANDLE srv{};
            DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
            uint32_t width = 0, height = 0;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            bool depth = false;
        };

        struct Texture
        {
            ComPtr<ID3D12Resource> res;
            D3D12_CPU_DESCRIPTOR_HANDLE srv{};
            uint32_t width = 0, height = 0;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            uint64_t lastUseFrame = 0;
            uint64_t contentHash = 0;      // sparse hash of the guest data, to notice updates
            uint64_t lastCheckFrame = ~0ull;
            uint32_t faces = 1;
            uint32_t levels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE rtv{};   // depth copies are drawn into
            // Guest bytes as last uploaded (level 0 of every face, then the mip chain). Set for small
            // textures right away and for big ones once they changed: changes are then found exactly
            // and only the changed 32x32-block tiles are converted and uploaded again.
            std::vector<uint8_t> shadow, shadowMips;
        };

        struct State
        {
            HWND hwnd = nullptr;
            ComPtr<IDXGIFactory4> factory;
            ComPtr<ID3D12Device> device;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<IDXGISwapChain3> swapchain;
            ComPtr<ID3D12CommandAllocator> allocators[kFrames];
            ComPtr<ID3D12GraphicsCommandList> list;
            ComPtr<ID3D12Fence> fence;
            HANDLE fenceEvent = nullptr;
            uint64_t fenceValues[kFrames] = {};
            uint64_t nextFence = 1;
            uint32_t frame = 0;
            uint64_t frameNumber = 0;
            bool recording = false;
            bool lost = false;               // device removed: stop rendering, keep the game running

            ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap, cpuViewHeap, viewHeap, samplerHeap, cpuSamplerHeap;
            uint32_t rtvSize = 0, dsvSize = 0, viewSize = 0, samplerSize = 0;
            uint32_t rtvCount = 0, dsvCount = 0, cpuViewCount = 0, cpuSamplerCount = 0;
            uint32_t viewCursor = 0, samplerCursor = 0;
            ComPtr<ID3D12Resource> backbuffers[2];

            ComPtr<ID3D12RootSignature> root;
            ComPtr<ID3D12Resource> shared;
            D3D12_RESOURCE_STATES sharedState = D3D12_RESOURCE_STATE_COMMON;
            D3D12_CPU_DESCRIPTOR_HANDLE sharedSrv{}, nullSrv2d{}, nullSrv3d{}, nullSrvCube{};
            ComPtr<ID3D12Resource> upload[kFrames];
            uint8_t* uploadPtr[kFrames] = {};
            uint64_t uploadCursor = 0;

            // Small resolves are copied back into guest memory: the CPU reads them (virtual
            // texture feedback decides which texture pages get streamed in).
            struct Writeback { uint64_t offset; uint32_t width, height, rowPitch, dest, endian; };
            ComPtr<ID3D12Resource> readback[kFrames];
            uint8_t* readbackPtr[kFrames] = {};
            uint64_t readbackCursor = 0;
            std::vector<Writeback> writebacks[kFrames];

            std::unordered_map<uint64_t, std::unique_ptr<Shader>> shaders;
            uint64_t activeVs = 0, activePs = 0;
            std::unordered_map<uint64_t, std::unique_ptr<PsoEntry>> psos;
            Worker worker;
            std::atomic<uint64_t> cacheHitsA{ 0 }, compiledA{ 0 }, compileFailuresA{ 0 }, psosFailedA{ 0 };
            std::atomic<uint64_t> compileUs{ 0 }, psoUs{ 0 };
            std::atomic<bool> cacheWriteWarned{ false };
            ComPtr<ID3DBlob> rectGs;

            std::map<uint64_t, RenderTarget> renderTargets;  // (edram base << 8 | format) / depth keys
            std::unordered_map<uint64_t, Texture> textures;
            std::unordered_map<uint32_t, Texture> resolved;  // by physical destination address
            uint32_t lastColorKeyBase = 0;
            RenderTarget* lastColor = nullptr;

            std::map<uint64_t, D3D12_CPU_DESCRIPTOR_HANDLE> samplerCache;
            std::unordered_map<uint64_t, uint32_t> samplerTables;   // per frame: hash -> table start

            std::vector<ComPtr<ID3D12Resource>> graveyard[kFrames];
            std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> freeViews;
            std::vector<std::pair<uint32_t, uint32_t>> uploadedRanges;   // shared memory copied this frame
            ComPtr<ID3D12RootSignature> blitRoot;
            ComPtr<ID3D12PipelineState> blitPso;
            ComPtr<ID3D12PipelineState> depthCopyPso;   // depth target -> R32_FLOAT texture

            pD3DCompile compile = nullptr;
            HRESULT (WINAPI* createBlob)(SIZE_T, ID3DBlob**) = nullptr;
            std::string cacheDir;
            uint64_t draws = 0, skipped = 0, resolves = 0;
            uint32_t frameDraws = 0, frameSkipped = 0, frameResolves = 0;
            double textureMs = 0;    // time spent converting textures per report period
            uint64_t lastPresentTicks = 0;
            uint32_t bbWidth = 1280, bbHeight = 720;
#ifdef _WIN32
            ComPtr<IDXGIAdapter3> adapter;
            ComPtr<ID3D12InfoQueue> infoQueue;
#endif
            Stats stats;
        };

        State* s = nullptr;

        uint64_t Hash(const void* data, size_t size, uint64_t h = 1469598103934665603ull)
        {
            auto* p = static_cast<const uint8_t*>(data);
            for (size_t i = 0; i < size; i++) { h ^= p[i]; h *= 1099511628211ull; }
            return h;
        }

        uint32_t Reg(uint32_t i) { return GpuReadRegister(i); }

        // Debug names show up in DRED page fault reports.
        void Name(ID3D12Object* o, const char* fmt, ...)
        {
            if (!o) return;
            char text[96];
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(text, sizeof(text), fmt, ap);
            va_end(ap);
            wchar_t w[96];
            size_t i = 0;
            for (; text[i] && i + 1 < 96; i++) w[i] = wchar_t(text[i]);
            w[i] = 0;
            o->SetName(reinterpret_cast<const WCHAR*>(w));
        }
        float RegF(uint32_t i) { uint32_t v = Reg(i); float f; memcpy(&f, &v, 4); return f; }

        D3D12_CPU_DESCRIPTOR_HANDLE CpuView()
        {
            if (!s->freeViews.empty())
            {
                D3D12_CPU_DESCRIPTOR_HANDLE r = s->freeViews.back();
                s->freeViews.pop_back();
                return r;
            }
            if (s->cpuViewCount >= kCpuViews)
            {
                static bool warned = false;
                if (!warned) LOGE("D3D12: out of CPU descriptors");
                warned = true;
                s->cpuViewCount = kCpuViews - 1;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE h = s->cpuViewHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += size_t(s->cpuViewCount++) * s->viewSize;
            return h;
        }

        void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
        {
            if (from == to) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.StateBefore = from;
            b.Transition.StateAfter = to;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            s->list->ResourceBarrier(1, &b);
        }

        // Returns (cpu pointer, gpu offset) of a chunk in the current frame's upload buffer.
        uint8_t* UploadAlloc(uint64_t size, uint64_t align, uint64_t& offset)
        {
            uint64_t o = (s->uploadCursor + align - 1) & ~(align - 1);
            if (o + size > kUploadSize) return nullptr;
            s->uploadCursor = o + size;
            offset = o;
            return s->uploadPtr[s->frame] + o;
        }

        D3D12_GPU_VIRTUAL_ADDRESS UploadData(const void* data, uint64_t size, uint64_t align = 256)
        {
            uint64_t off;
            uint8_t* p = UploadAlloc(size, align, off);
            if (!p) return 0;
            memcpy(p, data, size);
            return s->upload[s->frame]->GetGPUVirtualAddress() + off;
        }

        ComPtr<ID3D12Resource> CreateTexture(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t depthOrArray, D3D12_RESOURCE_DIMENSION dim,
                                             D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear = nullptr,
                                             uint32_t mipLevels = 1)
        {
            D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC d{};
            d.Dimension = dim;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = uint16_t(depthOrArray);
            d.MipLevels = uint16_t(mipLevels);
            d.Format = fmt;
            d.SampleDesc.Count = 1;
            d.Flags = flags;
            ComPtr<ID3D12Resource> r;
            if (FAILED(s->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, clear, IID_PPV_ARGS(&r))))
                return nullptr;
            return r;
        }

        // Never give up waiting: resetting the allocator or releasing resources the GPU still
        // uses is an invalid call and removes the device (seen on Intel UHD 620 after slow frames).
        void WaitForFrame(uint32_t f)
        {
            if (s->fence->GetCompletedValue() >= s->fenceValues[f]) return;
            s->fence->SetEventOnCompletion(s->fenceValues[f], s->fenceEvent);
            auto t0 = std::chrono::steady_clock::now();
            while (WaitForSingleObject(s->fenceEvent, 1000) == WAIT_TIMEOUT)
            {
                if (s->fence->GetCompletedValue() >= s->fenceValues[f]) break;
                if (FAILED(s->device->GetDeviceRemovedReason())) break;
                double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                LOGW("D3D12: still waiting for the GPU (%.0f s)", sec);
            }
        }

        void SubmitFrame(bool present);
        void EvictTextures();
        void CollectDebugMessages();

        void WaitIdle()
        {
            for (uint32_t f = 0; f < kFrames; f++) WaitForFrame(f);
        }

        // Writes the resolves read back with this frame slot into guest memory (tiled, 32 bpp).
        void FlushWritebacks(uint32_t f)
        {
            for (const auto& w : s->writebacks[f])
            {
                uint32_t pitchTexels = (w.width + 31) & ~31u;
                for (uint32_t y = 0; y < w.height; y++)
                    for (uint32_t x = 0; x < w.width; x++)
                    {
                        uint8_t b[4];
                        memcpy(b, s->readbackPtr[f] + w.offset + size_t(y) * w.rowPitch + size_t(x) * 4, 4);
                        SwapBlock(b, 4, w.endian);
                        uint64_t addr = uint64_t(w.dest) + uint64_t(TiledOffset2D(x, y, pitchTexels, 4)) * 4;
                        if (addr + 4 <= 0x20000000ull) memcpy(g_base + kPhysicalHeapBase + addr, b, 4);
                    }
            }
            s->writebacks[f].clear();
        }

        void BeginFrame()
        {
            if (s->recording) return;
            WaitForFrame(s->frame);
            if (s->readbackPtr[s->frame]) FlushWritebacks(s->frame);
            s->readbackCursor = 0;
            s->allocators[s->frame]->Reset();
            s->list->Reset(s->allocators[s->frame].Get(), nullptr);
            ID3D12DescriptorHeap* heaps[] = { s->viewHeap.Get(), s->samplerHeap.Get() };
            s->list->SetDescriptorHeaps(2, heaps);
            s->list->SetGraphicsRootSignature(s->root.Get());
            s->graveyard[s->frame].clear();
            s->uploadCursor = 0;
            s->uploadedRanges.clear();
            s->viewCursor = s->frame * kViewDescriptorsPerFrame;
            s->samplerCursor = s->frame * kSamplerTables * 32;
            s->samplerTables.clear();
            s->recording = true;
        }

        // ------------------------------------------------------------------ shaders

        bool ReadBinaryFile(const std::filesystem::path& path, std::vector<char>& out)
        {
            FILE* f = _wfopen(path.c_str(), L"rb");
            if (!f) return false;
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            out.resize(size > 0 ? size_t(size) : 0);
            size_t got = out.empty() ? 0 : fread(out.data(), 1, out.size(), f);
            fclose(f);
            return got == out.size() && !out.empty();
        }

        bool WriteBinaryFile(const std::filesystem::path& path, const void* data, size_t size)
        {
            FILE* f = _wfopen(path.c_str(), L"wb");
            if (!f) return false;
            bool ok = fwrite(data, 1, size, f) == size;
            ok = (fclose(f) == 0) && ok;
            return ok;
        }

        std::filesystem::path CachePath(const std::string& hlsl, const char* target, char (&name)[64])
        {
            uint64_t h = Hash(hlsl.data(), hlsl.size(), Hash(target, strlen(target)));
            snprintf(name, sizeof(name), "%016llX.cso", (unsigned long long)h);
            return std::filesystem::u8path(s->cacheDir) / name;
        }

        ComPtr<ID3DBlob> LoadCachedBlob(const std::string& hlsl, const char* target)
        {
            char name[64];
            std::vector<char> data;
            ComPtr<ID3DBlob> blob;
            if (!ReadBinaryFile(CachePath(hlsl, target, name), data)) return nullptr;
            if (!s->createBlob || FAILED(s->createBlob(data.size(), &blob))) return nullptr;
            memcpy(blob->GetBufferPointer(), data.data(), data.size());
            s->cacheHitsA++;
            return blob;
        }

        // Thread safe (runs on the worker threads as well).
        ComPtr<ID3DBlob> CompileHlsl(const std::string& hlsl, const char* target, const char* entry,
                                     UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL1)
        {
            if (ComPtr<ID3DBlob> cached = LoadCachedBlob(hlsl, target)) return cached;
            if (!s->compile) return nullptr;
            char name[64];
            std::filesystem::path cached = CachePath(hlsl, target, name);
            ComPtr<ID3DBlob> blob, errors;
            auto t0 = std::chrono::steady_clock::now();
            HRESULT hr = s->compile(hlsl.data(), hlsl.size(), name, nullptr, nullptr, entry, target,
                                    flags, 0, &blob, &errors);
            auto us = uint64_t(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
            s->compileUs += us;
            if (us > 250000) LOGI("D3D12: compiling %s %s took %llu ms (%zu bytes HLSL)", target, name, (unsigned long long)(us / 1000), hlsl.size());
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::u8path(s->cacheDir), ec);
            if (FAILED(hr))
            {
                LOGE("Shader compile failed (%s): %s", target, errors ? (const char*)errors->GetBufferPointer() : "?");
                s->compileFailuresA++;
                WriteBinaryFile(std::filesystem::u8path(s->cacheDir) / (std::string(name) + ".failed.hlsl"), hlsl.data(), hlsl.size());
                return nullptr;
            }
            s->compiledA++;
            if (!WriteBinaryFile(cached, blob->GetBufferPointer(), blob->GetBufferSize()) && !s->cacheWriteWarned.exchange(true))
                LOGW("D3D12: could not write the shader cache file %s (errno %d)", name, errno);
            return blob;
        }

        const char* kRectListGs = R"HLSL(
struct XeVSOut { float4 o[16] : TEXCOORD0; float4 pts : TEXCOORD16; float4 pos : SV_Position; };
XeVSOut Lerp3(XeVSOut a, XeVSOut b, XeVSOut c)
{
    XeVSOut r;
    [unroll] for (int i = 0; i < 16; i++) r.o[i] = b.o[i] + c.o[i] - a.o[i];
    r.pts = b.pts + c.pts - a.pts;
    r.pos = b.pos + c.pos - a.pos;
    return r;
}
[maxvertexcount(4)]
void main(triangle XeVSOut v[3], inout TriangleStream<XeVSOut> stream)
{
    // the longest edge is the diagonal; the remaining corner is the right angle
    float2 p0 = v[0].pos.xy / v[0].pos.w, p1 = v[1].pos.xy / v[1].pos.w, p2 = v[2].pos.xy / v[2].pos.w;
    float d01 = dot(p0 - p1, p0 - p1), d02 = dot(p0 - p2, p0 - p2), d12 = dot(p1 - p2, p1 - p2);
    XeVSOut a = v[0], b = v[1], c = v[2];
    if (d01 > d02 && d01 > d12) { a = v[2]; b = v[0]; c = v[1]; }
    else if (d02 > d01 && d02 > d12) { a = v[1]; b = v[0]; c = v[2]; }
    stream.Append(a); stream.Append(b); stream.Append(c); stream.Append(Lerp3(a, b, c));
}
)HLSL";

        void LoadShader(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate)
        {
            if (!sizeDwords || sizeDwords > 0x10000) return;
            std::vector<uint32_t> words(sizeDwords);
            for (uint32_t i = 0; i < sizeDwords; i++) words[i] = immediate ? immediate[i] : Load32(address + i * 4);
            uint64_t h = Hash(words.data(), words.size() * 4, type + 1);
            if (type == 0) s->activeVs = h; else s->activePs = h;
            if (s->shaders.count(h)) return;
            auto sh = std::make_unique<Shader>();
            sh->info = Translate(type == 0 ? ShaderStage::Vertex : ShaderStage::Pixel, words.data(), sizeDwords);
            if (!sh->info.error.empty()) LOGW("Shader %016llX: %s", (unsigned long long)h, sh->info.error.c_str());
            const char* target = type == 0 ? "vs_5_0" : "ps_5_0";
            Shader* raw = sh.get();
            s->shaders[h] = std::move(sh);
            if ((raw->blob = LoadCachedBlob(raw->info.hlsl, target)))
            {
                raw->state = 1;
                return;
            }
            // Straight-line shaders compile quickly with optimisation; the pc-switch ones (loops,
            // calls) take seconds each on weak CPUs, so those skip it.
            UINT flags = raw->info.structured ? D3DCOMPILE_OPTIMIZATION_LEVEL1 : D3DCOMPILE_SKIP_OPTIMIZATION;
            s->worker.Push([raw, target, flags] {
                ComPtr<ID3DBlob> blob = CompileHlsl(raw->info.hlsl, target, "main", flags);
                raw->blob = blob;
                raw->state.store(blob ? 1 : 2, std::memory_order_release);
            });
        }

        // ------------------------------------------------------------------ render targets

        DXGI_FORMAT ColorFormat(uint32_t xfmt)
        {
            switch (xfmt)
            {
            case 0: case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case 2: case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
            case 3: case 12: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case 4: return DXGI_FORMAT_R16G16_UNORM;
            case 5: return DXGI_FORMAT_R16G16B16A16_UNORM;
            case 6: return DXGI_FORMAT_R16G16_FLOAT;
            case 7: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case 14: return DXGI_FORMAT_R32_FLOAT;
            case 15: return DXGI_FORMAT_R32G32_FLOAT;
            default: return DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        }

        RenderTarget* GetRenderTarget(uint32_t edramBase, uint32_t xfmt, uint32_t width, uint32_t height, bool depth)
        {
            DXGI_FORMAT fmt = depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : ColorFormat(xfmt);
            uint64_t key = (uint64_t(depth) << 63) | (uint64_t(edramBase) << 32) | (uint64_t(fmt) << 24);
            auto it = s->renderTargets.find(key);
            if (it != s->renderTargets.end() && it->second.width >= width && it->second.height >= height) return &it->second;
            if (it != s->renderTargets.end())
            {
                // keep the old resource alive until the GPU is done with this frame
                s->graveyard[s->frame].push_back(it->second.res);
                width = std::max(width, it->second.width);
                height = std::max(height, it->second.height);
            }
            RenderTarget rt;
            rt.width = std::max<uint32_t>(width, 16);
            rt.height = std::max<uint32_t>(height, 16);
            rt.format = fmt;
            rt.depth = depth;
            D3D12_CLEAR_VALUE clear{};
            clear.Format = fmt;
            if (depth) clear.DepthStencil.Depth = 1.0f;
            rt.state = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
            // depth targets are typeless so the post passes can read depth (resolve with src 4)
            rt.res = CreateTexture(depth ? DXGI_FORMAT_R24G8_TYPELESS : fmt, rt.width, rt.height, 1, D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                   depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt.state, &clear);
            if (!rt.res) return nullptr;
            Name(rt.res.Get(), "%s target base %u %ux%u", depth ? "depth" : "color", edramBase, rt.width, rt.height);
            if (depth)
            {
                rt.rtv = s->dsvHeap->GetCPUDescriptorHandleForHeapStart();
                rt.rtv.ptr += size_t(s->dsvCount++ % 256) * s->dsvSize;
                D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
                dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                s->device->CreateDepthStencilView(rt.res.Get(), &dv, rt.rtv);
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                rt.srv = CpuView();
                s->device->CreateShaderResourceView(rt.res.Get(), &sv, rt.srv);
            }
            else
            {
                rt.rtv = s->rtvHeap->GetCPUDescriptorHandleForHeapStart();
                rt.rtv.ptr += size_t(2 + s->rtvCount++ % 1000) * s->rtvSize;
                s->device->CreateRenderTargetView(rt.res.Get(), nullptr, rt.rtv);
                rt.srv = CpuView();
                s->device->CreateShaderResourceView(rt.res.Get(), nullptr, rt.srv);
            }
            LOGI("D3D12: render target %s base %u %ux%u format %u", depth ? "depth" : "color", edramBase, rt.width, rt.height, unsigned(fmt));
            s->renderTargets[key] = std::move(rt);
            return &s->renderTargets[key];
        }

        void Transition(RenderTarget* rt, D3D12_RESOURCE_STATES to)
        {
            Barrier(rt->res.Get(), rt->state, to);
            rt->state = to;
        }

        // ------------------------------------------------------------------ textures & samplers

        DXGI_FORMAT DxgiFor(HostFormat f)
        {
            switch (f)
            {
            case HostFormat::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case HostFormat::BC1: return DXGI_FORMAT_BC1_UNORM;
            case HostFormat::BC2: return DXGI_FORMAT_BC2_UNORM;
            case HostFormat::BC3: return DXGI_FORMAT_BC3_UNORM;
            case HostFormat::BC4: return DXGI_FORMAT_BC4_UNORM;
            case HostFormat::BC5: return DXGI_FORMAT_BC5_UNORM;
            case HostFormat::R8: return DXGI_FORMAT_R8_UNORM;
            case HostFormat::RG8: return DXGI_FORMAT_R8G8_UNORM;
            case HostFormat::R16F: return DXGI_FORMAT_R16_FLOAT;
            case HostFormat::RG16F: return DXGI_FORMAT_R16G16_FLOAT;
            case HostFormat::RGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case HostFormat::R32F: return DXGI_FORMAT_R32_FLOAT;
            case HostFormat::RG32F: return DXGI_FORMAT_R32G32_FLOAT;
            case HostFormat::RGBA32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
            case HostFormat::RGBA16: return DXGI_FORMAT_R16G16B16A16_UNORM;
            case HostFormat::RG16: return DXGI_FORMAT_R16G16_UNORM;
            default: return DXGI_FORMAT_UNKNOWN;
            }
        }

        UINT ComponentMapping(uint32_t swz)
        {
            UINT c[4];
            for (int i = 0; i < 4; i++)
            {
                uint32_t v = (swz >> (3 * i)) & 7;
                c[i] = v < 4 ? v : v == 4 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
            }
            return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(c[0], c[1], c[2], c[3]);
        }

        const D3D12_RESOURCE_STATES kTextureState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        // Cheap fingerprint of a texture's guest memory: 16 bytes every few hundred bytes.
        uint64_t TextureContentHash(const TextureInfo& t, uint32_t faces)
        {
            uint64_t size = uint64_t(TextureSliceBytes(t)) * faces;
            uint32_t base = t.baseAddress & 0x1FFFFFFF;
            if (!size || base + size > 0x20000000ull) return 0;
            const uint8_t* p = g_base + kPhysicalHeapBase + base;
            uint64_t stride = std::max<uint64_t>(256, (size / 4096) & ~15ull);
            uint64_t h = 1469598103934665603ull;
            auto mix = [&](const uint8_t* q, uint64_t n) {
                uint64_t st = std::max<uint64_t>(256, (n / 4096) & ~15ull);
                for (uint64_t o = 0; o + 16 <= n; o += st)
                {
                    uint64_t a, b;
                    memcpy(&a, q + o, 8);
                    memcpy(&b, q + o + 8, 8);
                    h = (h ^ a) * 1099511628211ull;
                    h = (h ^ b) * 1099511628211ull;
                }
            };
            mix(p, size);
            (void)stride;
            // the CPU updates lower levels on their own (virtual texture page table)
            uint32_t mipBytes = TextureMipChainBytes(t);
            uint32_t mipBase = t.mipAddress & 0x1FFFFFFF;
            if (mipBytes && uint64_t(mipBase) + mipBytes <= 0x20000000ull) mix(g_base + kPhysicalHeapBase + mipBase, mipBytes);
            return h;
        }

        // Converts a rectangle (in blocks) of one level of one face and records the copy into the
        // texture (resource in COPY_DEST). Whole level: bw = bh = ~0u.
        bool UploadTextureRegion(Texture& tex, const TextureInfo& t, uint32_t face, uint32_t level,
                                 uint32_t bx, uint32_t by, uint32_t bw, uint32_t bh)
        {
            HostFormat hf;
            static thread_local std::vector<uint8_t> pixels;
            uint32_t rowPitch;
            uint32_t bs = BlockSize(t.format);
            bool bc = bs == 4;
            uint32_t lw = std::max(1u, t.width >> level), lh = std::max(1u, t.height >> level);
            uint32_t levelBw = (lw + bs - 1) / bs, levelBh = (lh + bs - 1) / bs;
            if (bx >= levelBw || by >= levelBh) return true;
            bw = std::min(bw, levelBw - bx);
            bh = std::min(bh, levelBh - by);
            auto c0 = std::chrono::steady_clock::now();
            bool converted = ConvertTextureRegion(t, g_base + kPhysicalHeapBase, face, level, bx, by, bw, bh, hf, pixels, rowPitch);
            s->textureMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
            if (!converted) return false;
            uint32_t rows = bh;
            uint32_t alignedPitch = (rowPitch + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
            uint64_t off;
            uint8_t* dst = UploadAlloc(uint64_t(alignedPitch) * rows, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, off);
            if (!dst) return false;
            for (uint32_t r = 0; r < rows; r++) memcpy(dst + size_t(r) * alignedPitch, &pixels[size_t(r) * rowPitch], rowPitch);
            // texels covered by the region; block formats copy whole blocks (also past the edge of
            // levels smaller than 4x4, which D3D12 allows for the block-aligned size)
            uint32_t w = bc ? bw * 4 : std::min(bw, lw - bx);
            uint32_t h = bc ? bh * 4 : std::min(bh, lh - by);
            D3D12_TEXTURE_COPY_LOCATION src{}, dstLoc{};
            src.pResource = s->upload[s->frame].Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = off;
            src.PlacedFootprint.Footprint.Format = tex.format;
            src.PlacedFootprint.Footprint.Width = w;
            src.PlacedFootprint.Footprint.Height = h;
            src.PlacedFootprint.Footprint.Depth = 1;
            src.PlacedFootprint.Footprint.RowPitch = alignedPitch;
            dstLoc.pResource = tex.res.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = face * tex.levels + level;
            D3D12_BOX box{ 0, 0, 0, w, h, 1 };
            // Block-compressed levels smaller than 4x4 (mip tails): a box would reach past the
            // subresource, which D3D12 rejects (Close fails -> device removed, INVALID_CALL);
            // without a box the whole 4x4 footprint is copied, which is allowed.
            bool tinyBc = bc && bx == 0 && by == 0 && (lw < 4 || lh < 4);
            s->list->CopyTextureRegion(&dstLoc, bx * bs, by * bs, 0, &src, tinyBc ? nullptr : &box);
            return true;
        }

        // Converts every face and level and records the copies (resource in COPY_DEST).
        bool UploadTextureData(Texture& tex, const TextureInfo& t, uint32_t firstLevel = 0, uint32_t lastLevel = ~0u)
        {
            for (uint32_t face = 0; face < tex.faces; face++)
                for (uint32_t level = firstLevel; level < tex.levels && level <= lastLevel; level++)
                    if (!UploadTextureRegion(tex, t, face, level, 0, 0, ~0u, ~0u)) return false;
            return true;
        }

        struct GuestRanges { uint32_t base0 = 0; uint64_t size0 = 0; uint32_t mipBase = 0; uint64_t mipBytes = 0; bool ok = false; };

        GuestRanges TextureGuestRanges(const Texture& tex, const TextureInfo& t)
        {
            GuestRanges g;
            g.base0 = t.baseAddress & 0x1FFFFFFF;
            g.size0 = uint64_t(TextureSliceBytes(t)) * tex.faces;
            if (tex.levels > 1)
            {
                g.mipBase = t.mipAddress & 0x1FFFFFFF;
                g.mipBytes = TextureMipChainBytes(t);
            }
            g.ok = g.size0 && g.base0 + g.size0 <= 0x20000000ull && g.mipBase + g.mipBytes <= 0x20000000ull;
            return g;
        }

        void TakeShadow(Texture& tex, const GuestRanges& g)
        {
            const uint8_t* mem = g_base + kPhysicalHeapBase;
            tex.shadow.assign(mem + g.base0, mem + g.base0 + g.size0);
            if (g.mipBytes) tex.shadowMips.assign(mem + g.mipBase, mem + g.mipBase + g.mipBytes);
        }

        // Once per frame and texture: uploads what the game changed in guest memory.
        void RefreshTexture(Texture& tex, const TextureInfo& t)
        {
            GuestRanges g = TextureGuestRanges(tex, t);
            if (!g.ok) return;
            const uint8_t* mem = g_base + kPhysicalHeapBase;
            if (tex.shadow.empty())
            {
                // big textures that never changed: sparse fingerprint
                uint64_t h = TextureContentHash(t, tex.faces);
                if (h == tex.contentHash) return;
                tex.contentHash = h;
                Barrier(tex.res.Get(), kTextureState, D3D12_RESOURCE_STATE_COPY_DEST);
                bool ok = UploadTextureData(tex, t);
                Barrier(tex.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kTextureState);
                if (ok) { s->stats.textureUpdates++; TakeShadow(tex, g); }
                return;
            }

            bool mipsChanged = g.mipBytes && (tex.shadowMips.size() != g.mipBytes || memcmp(tex.shadowMips.data(), mem + g.mipBase, g.mipBytes) != 0);
            bool level0Changed = tex.shadow.size() != g.size0 || memcmp(tex.shadow.data(), mem + g.base0, g.size0) != 0;
            if (!level0Changed && !mipsChanged) return;

            Barrier(tex.res.Get(), kTextureState, D3D12_RESOURCE_STATE_COPY_DEST);
            bool ok = true;
            if (level0Changed)
            {
                // tiled single-face textures: one 32x32-block macro tile is 1024 blocks in a row in memory
                uint32_t addr, bytes, pitchBlocks;
                bool packed = false;
                uint32_t bpb = BytesPerBlock(t.format);
                bool partial = t.tiled && tex.faces == 1 && tex.shadow.size() == g.size0 && bpb &&
                               TextureLevelGuestRange(t, 0, 0, addr, bytes, pitchBlocks, packed) && !packed;
                std::vector<uint32_t> dirty;
                uint32_t tileBytes = 1024 * bpb, tilesPerRow = ((pitchBlocks + 31) & ~31u) / 32, tiles = 0;
                if (partial)
                {
                    tiles = uint32_t(g.size0 / tileBytes);
                    for (uint32_t i = 0; i < tiles; i++)
                        if (memcmp(tex.shadow.data() + size_t(i) * tileBytes, mem + g.base0 + size_t(i) * tileBytes, tileBytes) != 0)
                            dirty.push_back(i);
                    partial = !dirty.empty() && dirty.size() * 2 <= tiles && tilesPerRow;
                }
                if (partial)
                {
                    for (uint32_t i : dirty)
                        ok &= UploadTextureRegion(tex, t, 0, 0, (i % tilesPerRow) * 32, (i / tilesPerRow) * 32, 32, 32);
                    s->stats.texturePartialUpdates++;
                }
                else
                    for (uint32_t face = 0; face < tex.faces; face++) ok &= UploadTextureRegion(tex, t, face, 0, 0, 0, ~0u, ~0u);
                memcpy(tex.shadow.data(), mem + g.base0, g.size0);
            }
            if (mipsChanged)
            {
                ok &= UploadTextureData(tex, t, 1);
                tex.shadowMips.assign(mem + g.mipBase, mem + g.mipBase + g.mipBytes);
            }
            Barrier(tex.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kTextureState);
            if (ok) s->stats.textureUpdates++;
        }

        // Returns an SRV for the texture fetch constant (or null).
        bool GetTextureSrv(uint32_t slot, uint32_t dimension, D3D12_CPU_DESCRIPTOR_HANDLE& out, float4* sizeOut)
        {
            uint32_t f[6];
            for (int i = 0; i < 6; i++) f[i] = Reg(SHADER_CONSTANT_FETCH_00_0 + slot * 6 + i);
            TextureInfo t = ParseTextureFetch(f);
            if (!t.valid) return false;
            if (sizeOut) *sizeOut = { 1.0f / t.width, 1.0f / t.height, float(t.width), float(t.height) };

            // render-to-texture: a resolve wrote this address
            auto rit = s->resolved.find(t.baseAddress & 0x1FFFFFFF);
            if (rit != s->resolved.end() && dimension != 2 && dimension != 3)
            {
                static std::unordered_map<uint32_t, uint32_t> logged;
                if (logged.emplace(t.baseAddress, t.format).second)
                    LOGI("D3D12: resolve %08X is sampled as format %u %ux%u (pitch %u, %s) - resolved as %ux%u", t.baseAddress, t.format,
                         t.width, t.height, t.pitch, t.tiled ? "tiled" : "linear", rit->second.width, rit->second.height);
                out = rit->second.srv;
                return true;
            }

            uint64_t key = Hash(f, sizeof(f)) ^ (uint64_t(dimension) << 60);
            auto it = s->textures.find(key);
            if (it != s->textures.end())
            {
                Texture& tex = it->second;
                tex.lastUseFrame = s->frameNumber;
                // The game rewrites some textures in place (virtual texture page caches, the
                // page table, UI, videos): check once per frame and upload what changed.
                if (tex.lastCheckFrame != s->frameNumber)
                {
                    tex.lastCheckFrame = s->frameNumber;
                    RefreshTexture(tex, t);
                }
                out = tex.srv;
                return true;
            }

            if (dimension == 2) return false;  // 3D textures not uploaded yet
            Texture tex;
            tex.faces = (dimension == 3) ? 6 : 1;
            tex.width = t.width;
            tex.height = t.height;
            tex.format = DxgiFor(HostFormatFor(t.format));
            if (tex.format == DXGI_FORMAT_UNKNOWN) return false;
            bool bc = BlockSize(t.format) == 4;
            uint32_t resW = bc ? (t.width + 3) & ~3u : t.width, resH = bc ? (t.height + 3) & ~3u : t.height;
            if (dimension != 3)
            {
                // all mip levels: the virtual texture page table only has entries in the lower ones
                uint32_t maxLevels = 1;
                while ((std::max(resW, resH) >> maxLevels) > 0) maxLevels++;
                tex.levels = std::min(TextureLevelCount(t), maxLevels);
            }
            tex.res = CreateTexture(tex.format, resW, resH, tex.faces, D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, tex.levels);
            if (!tex.res) return false;
            Name(tex.res.Get(), "texture %08X %ux%u fmt %u", t.baseAddress, t.width, t.height, t.format);
            if (!UploadTextureData(tex, t))
            {
                s->graveyard[s->frame].push_back(tex.res);
                return false;
            }
            Barrier(tex.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kTextureState);
            tex.contentHash = TextureContentHash(t, tex.faces);
            tex.lastCheckFrame = s->frameNumber;
            {
                // small textures (the virtual texture page table above all) are compared exactly from
                // the start: a fingerprint misses single changed entries
                GuestRanges g = TextureGuestRanges(tex, t);
                if (g.ok && g.size0 + g.mipBytes <= (2u << 20)) TakeShadow(tex, g);
            }

            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = tex.format;
            sd.Shader4ComponentMapping = ComponentMapping(t.swizzle);
            if (dimension == 3)
            {
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                sd.TextureCube.MipLevels = 1;
            }
            else
            {
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = tex.levels;
            }
            tex.srv = CpuView();
            s->device->CreateShaderResourceView(tex.res.Get(), &sd, tex.srv);
            tex.lastUseFrame = s->frameNumber;
            out = tex.srv;
            s->textures[key] = std::move(tex);
            return true;
        }

        D3D12_TEXTURE_ADDRESS_MODE AddressMode(uint32_t clamp)
        {
            switch (clamp)
            {
            case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
            case 2: case 4: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
            default: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            }
        }

        D3D12_CPU_DESCRIPTOR_HANDLE GetSampler(uint32_t slot)
        {
            uint32_t f[6];
            for (int i = 0; i < 6; i++) f[i] = Reg(SHADER_CONSTANT_FETCH_00_0 + slot * 6 + i);
            TextureInfo t = ParseTextureFetch(f);
            uint64_t key = t.clampX | (t.clampY << 3) | (t.clampZ << 6) | (t.magFilter << 9) | (t.minFilter << 11) | (uint64_t(t.anisoFilter) << 13);
            auto it = s->samplerCache.find(key);
            if (it != s->samplerCache.end()) return it->second;
            D3D12_SAMPLER_DESC d{};
            bool linMag = t.magFilter != 0, linMin = t.minFilter != 0;
            d.Filter = t.anisoFilter > 1 ? D3D12_FILTER_ANISOTROPIC
                     : linMag && linMin ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                     : linMag ? D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT
                     : linMin ? D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
            d.AddressU = AddressMode(t.clampX);
            d.AddressV = AddressMode(t.clampY);
            d.AddressW = AddressMode(t.clampZ);
            d.MaxAnisotropy = std::min<uint32_t>(1u << std::min<uint32_t>(t.anisoFilter, 4), 16);
            d.MaxLOD = D3D12_FLOAT32_MAX;
            D3D12_CPU_DESCRIPTOR_HANDLE h = s->cpuSamplerHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += size_t(s->cpuSamplerCount++ % 1024) * s->samplerSize;
            s->device->CreateSampler(&d, h);
            s->samplerCache[key] = h;
            return h;
        }

        // ------------------------------------------------------------------ pipeline state

        D3D12_BLEND Blend(uint32_t b)
        {
            switch (b)
            {
            case 0: return D3D12_BLEND_ZERO;
            case 1: return D3D12_BLEND_ONE;
            case 4: return D3D12_BLEND_SRC_COLOR;
            case 5: return D3D12_BLEND_INV_SRC_COLOR;
            case 6: return D3D12_BLEND_SRC_ALPHA;
            case 7: return D3D12_BLEND_INV_SRC_ALPHA;
            case 8: return D3D12_BLEND_DEST_COLOR;
            case 9: return D3D12_BLEND_INV_DEST_COLOR;
            case 10: return D3D12_BLEND_DEST_ALPHA;
            case 11: return D3D12_BLEND_INV_DEST_ALPHA;
            case 12: case 14: return D3D12_BLEND_BLEND_FACTOR;
            case 13: case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
            case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
            default: return D3D12_BLEND_ONE;
            }
        }

        D3D12_BLEND_OP BlendOp(uint32_t o)
        {
            switch (o)
            {
            case 1: return D3D12_BLEND_OP_SUBTRACT;
            case 2: return D3D12_BLEND_OP_MIN;
            case 3: return D3D12_BLEND_OP_MAX;
            case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
            default: return D3D12_BLEND_OP_ADD;
            }
        }

        ID3D12PipelineState* GetPso(Shader& vs, Shader& ps, bool rectList, D3D12_PRIMITIVE_TOPOLOGY_TYPE topo,
                                    DXGI_FORMAT* rtFormats, uint32_t rtCount, bool depth)
        {
            uint32_t blend[4] = { Reg(RB_BLENDCONTROL0), Reg(RB_BLENDCONTROL1), Reg(RB_BLENDCONTROL2), Reg(RB_BLENDCONTROL3) };
            uint32_t state[9] = { Reg(RB_DEPTHCONTROL), Reg(RB_COLOR_MASK), Reg(PA_SU_SC_MODE_CNTL), Reg(RB_STENCILREFMASK) & 0xFFFF00,
                                  uint32_t(topo), rtCount, depth, rectList, s->stats.options.wireframe ? 1u : 0u };
            uint64_t key = Hash(blend, sizeof(blend), Hash(state, sizeof(state), Hash(rtFormats, sizeof(DXGI_FORMAT) * rtCount)));
            key ^= Hash(&s->activeVs, 8) ^ (Hash(&s->activePs, 8) << 1);
            auto it = s->psos.find(key);
            if (it != s->psos.end())
                return it->second->state.load(std::memory_order_acquire) == 1 ? it->second->pso.Get() : nullptr;

            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = s->root.Get();
            d.VS = { vs.blob->GetBufferPointer(), vs.blob->GetBufferSize() };
            d.PS = { ps.blob->GetBufferPointer(), ps.blob->GetBufferSize() };
            if (rectList && s->rectGs) d.GS = { s->rectGs->GetBufferPointer(), s->rectGs->GetBufferSize() };

            uint32_t colorMask = Reg(RB_COLOR_MASK);
            for (uint32_t i = 0; i < rtCount; i++)
            {
                uint32_t b = blend[i];
                auto& rt = d.BlendState.RenderTarget[i];
                rt.SrcBlend = Blend(b & 31);
                rt.BlendOp = BlendOp((b >> 5) & 7);
                rt.DestBlend = Blend((b >> 8) & 31);
                rt.SrcBlendAlpha = Blend((b >> 16) & 31);
                rt.BlendOpAlpha = BlendOp((b >> 21) & 7);
                rt.DestBlendAlpha = Blend((b >> 24) & 31);
                // the alpha factors may not use color sources
                auto toAlpha = [](D3D12_BLEND x) {
                    if (x == D3D12_BLEND_SRC_COLOR) return D3D12_BLEND_SRC_ALPHA;
                    if (x == D3D12_BLEND_INV_SRC_COLOR) return D3D12_BLEND_INV_SRC_ALPHA;
                    if (x == D3D12_BLEND_DEST_COLOR) return D3D12_BLEND_DEST_ALPHA;
                    if (x == D3D12_BLEND_INV_DEST_COLOR) return D3D12_BLEND_INV_DEST_ALPHA;
                    return x;
                };
                rt.SrcBlendAlpha = toAlpha(rt.SrcBlendAlpha);
                rt.DestBlendAlpha = toAlpha(rt.DestBlendAlpha);
                rt.BlendEnable = !(rt.SrcBlend == D3D12_BLEND_ONE && rt.DestBlend == D3D12_BLEND_ZERO && rt.BlendOp == D3D12_BLEND_OP_ADD &&
                                   rt.SrcBlendAlpha == D3D12_BLEND_ONE && rt.DestBlendAlpha == D3D12_BLEND_ZERO && rt.BlendOpAlpha == D3D12_BLEND_OP_ADD);
                rt.RenderTargetWriteMask = UINT8((colorMask >> (4 * i)) & 15);
                rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            }
            d.BlendState.IndependentBlendEnable = TRUE;
            d.SampleMask = UINT_MAX;

            uint32_t mode = Reg(PA_SU_SC_MODE_CNTL);
            d.RasterizerState.FillMode = s->stats.options.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
            bool cullFront = mode & 1, cullBack = mode & 2;
            d.RasterizerState.CullMode = rectList ? D3D12_CULL_MODE_NONE : cullFront ? D3D12_CULL_MODE_FRONT : cullBack ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
            d.RasterizerState.FrontCounterClockwise = (mode & 4) ? TRUE : FALSE;
            d.RasterizerState.DepthClipEnable = TRUE;

            uint32_t dc = Reg(RB_DEPTHCONTROL);
            static const D3D12_COMPARISON_FUNC cmp[] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
                D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
                D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
            d.DepthStencilState.DepthEnable = depth && (dc & 2);
            d.DepthStencilState.DepthWriteMask = (dc & 4) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            d.DepthStencilState.DepthFunc = cmp[(dc >> 4) & 7];
            d.DepthStencilState.StencilEnable = FALSE;
            d.InputLayout = { nullptr, 0 };
            d.PrimitiveTopologyType = topo;
            d.NumRenderTargets = rtCount;
            for (uint32_t i = 0; i < rtCount; i++) d.RTVFormats[i] = rtFormats[i];
            d.DSVFormat = depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_UNKNOWN;
            d.SampleDesc.Count = 1;

            // created on a worker; the draw is skipped until the pipeline exists
            auto entry = std::make_unique<PsoEntry>();
            PsoEntry* e = entry.get();
            s->psos[key] = std::move(entry);
            ComPtr<ID3DBlob> vsBlob = vs.blob, psBlob = ps.blob, gsBlob = rectList ? s->rectGs : nullptr;
            s->worker.Push([d, e, vsBlob, psBlob, gsBlob] {
                ComPtr<ID3D12PipelineState> pso;
                auto p0 = std::chrono::steady_clock::now();
                HRESULT hr = s->device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
                auto us = uint64_t(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - p0).count());
                s->psoUs += us;
                if (us > 250000) LOGI("D3D12: pipeline creation took %llu ms", (unsigned long long)(us / 1000));
                if (FAILED(hr))
                {
                    LOGW("D3D12: pipeline creation failed (0x%08X)", unsigned(hr));
                    s->psosFailedA++;
                    e->state.store(2, std::memory_order_release);
                    return;
                }
                e->pso = pso;
                e->state.store(1, std::memory_order_release);
            });
            return nullptr;
        }

        // ------------------------------------------------------------------ resolves

        void Resolve()
        {
            s->resolves++;
            s->frameResolves++;
            uint32_t copyControl = Reg(RB_COPY_CONTROL);
            uint32_t src = copyControl & 7;
            uint32_t surface = Reg(RB_SURFACE_INFO);
            uint32_t pitch = surface & 0x3FFF;
            uint32_t destBase = Reg(RB_COPY_DEST_BASE) & 0x1FFFFFFF;
            uint32_t destPitch = Reg(RB_COPY_DEST_PITCH);
            uint32_t dw = destPitch & 0x3FFF, dh = (destPitch >> 16) & 0x3FFF;
            uint32_t colorInfo = Reg(src == 0 ? RB_COLOR_INFO : src == 1 ? RB_COLOR1_INFO : src == 2 ? RB_COLOR2_INFO : RB_COLOR3_INFO);
            uint32_t copyCommand = (copyControl >> 20) & 3;
            // destination size is given in 4x4 blocks for block formats (depth copies as k_DXT4_5)
            uint32_t destFormat = (Reg(RB_COPY_DEST_INFO) >> 7) & 0x3F;
            if (BlockSize(destFormat) == 4) { dw *= 4; dh *= 4; }

            if (src == 4 && copyCommand != 3 && dw && dh && s->depthCopyPso)
            {
                uint32_t depthInfo = Reg(RB_DEPTH_INFO);
                RenderTarget* ds = GetRenderTarget(depthInfo & 0xFFF, 0, std::max(pitch, dw), std::max<uint32_t>(dh, 16), true);
                if (ds && s->viewCursor + 1 <= (s->frame + 1) * kViewDescriptorsPerFrame)
                {
                    Texture& out = s->resolved[destBase];
                    const D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    if (!out.res || out.width != dw || out.height != dh || out.format != DXGI_FORMAT_R32_FLOAT)
                    {
                        if (out.res)
                        {
                            s->graveyard[s->frame].push_back(out.res);
                            s->freeViews.push_back(out.srv);
                        }
                        out = Texture{};
                        out.res = CreateTexture(DXGI_FORMAT_R32_FLOAT, dw, dh, 1, D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        out.width = dw;
                        out.height = dh;
                        out.format = DXGI_FORMAT_R32_FLOAT;
                        out.srv = CpuView();
                        s->device->CreateShaderResourceView(out.res.Get(), nullptr, out.srv);
                        out.rtv = s->rtvHeap->GetCPUDescriptorHandleForHeapStart();
                        out.rtv.ptr += size_t(2 + s->rtvCount++ % 1000) * s->rtvSize;
                        s->device->CreateRenderTargetView(out.res.Get(), nullptr, out.rtv);
                    }
                    else Barrier(out.res.Get(), readState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    if (out.res)
                    {
                        Transition(ds, readState);
                        D3D12_CPU_DESCRIPTOR_HANDLE dst = s->viewHeap->GetCPUDescriptorHandleForHeapStart();
                        dst.ptr += size_t(s->viewCursor) * s->viewSize;
                        D3D12_GPU_DESCRIPTOR_HANDLE gpu = s->viewHeap->GetGPUDescriptorHandleForHeapStart();
                        gpu.ptr += uint64_t(s->viewCursor) * s->viewSize;
                        s->viewCursor++;
                        s->device->CopyDescriptorsSimple(1, dst, ds->srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        s->list->OMSetRenderTargets(1, &out.rtv, FALSE, nullptr);
                        s->list->SetGraphicsRootSignature(s->blitRoot.Get());
                        s->list->SetPipelineState(s->depthCopyPso.Get());
                        s->list->SetGraphicsRootDescriptorTable(0, gpu);
                        float one[4] = { 1, 1, 0, 0 };
                        s->list->SetGraphicsRoot32BitConstants(1, 4, one, 0);
                        D3D12_VIEWPORT vp{ 0, 0, float(dw), float(dh), 0, 1 };
                        D3D12_RECT sc{ 0, 0, LONG(dw), LONG(dh) };
                        s->list->RSSetViewports(1, &vp);
                        s->list->RSSetScissorRects(1, &sc);
                        s->list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        s->list->DrawInstanced(3, 1, 0, 0);
                        Barrier(out.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, readState);
                        Transition(ds, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                        s->list->SetGraphicsRootSignature(s->root.Get());
                    }
                }
            }

            if (src < 4 && copyCommand != 3 && dw && dh)
            {
                RenderTarget* rt = GetRenderTarget(colorInfo & 0xFFF, (colorInfo >> 16) & 15, std::max(pitch, dw), std::max<uint32_t>(dh, 16), false);
                if (rt)
                {
                    Texture& out = s->resolved[destBase];
                    if (!out.res || out.width != dw || out.height != dh || out.format != rt->format)
                    {
                        if (out.res)
                        {
                            s->graveyard[s->frame].push_back(out.res);
                            s->freeViews.push_back(out.srv);
                        }
                        out.res = CreateTexture(rt->format, dw, dh, 1, D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_FLAG_NONE,
                                                D3D12_RESOURCE_STATE_COPY_DEST);
                        Name(out.res.Get(), "resolve %08X %ux%u", destBase, dw, dh);
                        out.width = dw;
                        out.height = dh;
                        out.format = rt->format;
                        out.srv = CpuView();
                        s->device->CreateShaderResourceView(out.res.Get(), nullptr, out.srv);
                    }
                    else Barrier(out.res.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                    Transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    D3D12_TEXTURE_COPY_LOCATION a{}, b{};
                    a.pResource = out.res.Get();
                    a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    b.pResource = rt->res.Get();
                    b.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box{ 0, 0, 0, std::min(dw, rt->width), std::min(dh, rt->height), 1 };
                    s->list->CopyTextureRegion(&a, 0, 0, 0, &b, &box);
                    // Small 32-bit resolves are copied back for the CPU. Never for block-format
                    // destinations (k_DXT4_5, used for the virtual texture feedback): their size is given
                    // in 4x4 blocks of 16 bytes and the old 32-bit write-back of dw x dh texels ran 96 KB
                    // past the 32 KB feedback buffer into the page table right behind it (0E1A7000) -
                    // that was the green / banded world.
                    if (rt->format == DXGI_FORMAT_R8G8B8A8_UNORM && BlockSize(destFormat) == 1 && dw * dh <= 512 * 512 && s->readbackPtr[s->frame])
                    {
                        uint32_t bw = box.right, bh = box.bottom;
                        uint32_t rowPitch = (bw * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
                        uint64_t offset = (s->readbackCursor + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
                        if (offset + uint64_t(rowPitch) * bh <= kReadbackSize)
                        {
                            D3D12_TEXTURE_COPY_LOCATION rb{};
                            rb.pResource = s->readback[s->frame].Get();
                            rb.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                            rb.PlacedFootprint.Offset = offset;
                            rb.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, bw, bh, 1, rowPitch };
                            s->list->CopyTextureRegion(&rb, 0, 0, 0, &b, &box);
                            s->readbackCursor = offset + uint64_t(rowPitch) * bh;
                            s->writebacks[s->frame].push_back({ offset, bw, bh, rowPitch, destBase, Reg(RB_COPY_DEST_INFO) & 7 });
                        }
                    }
                    Transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    Barrier(out.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    s->lastColor = rt;
                }
            }

            // clears that accompany the resolve
            if (copyControl & (1 << 8))
            {
                RenderTarget* rt = GetRenderTarget(colorInfo & 0xFFF, (colorInfo >> 16) & 15, std::max<uint32_t>(pitch, 16), 720, false);
                if (rt)
                {
                    uint32_t c = Reg(RB_COLOR_CLEAR);
                    float color[4] = { ((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, (c >> 24) / 255.0f };
                    Transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    s->list->ClearRenderTargetView(rt->rtv, color, 0, nullptr);
                }
            }
            if (copyControl & (1 << 9))
            {
                uint32_t depthInfo = Reg(RB_DEPTH_INFO);
                RenderTarget* ds = GetRenderTarget(depthInfo & 0xFFF, 0, std::max<uint32_t>(pitch, 16), 720, true);
                if (ds)
                {
                    uint32_t d = Reg(RB_DEPTH_CLEAR);
                    s->list->ClearDepthStencilView(ds->rtv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, float(d >> 8) / 16777215.0f, uint8_t(d & 255), 0, nullptr);
                }
            }
        }

        // ------------------------------------------------------------------ draws

        void UploadShared(uint32_t physical, uint32_t size)
        {
            physical &= 0x1FFFFFFF;
            if (!size || uint64_t(physical) + size > kSharedSize) return;
            // vertex buffers are often shared by many draws: copy each range once per frame
            for (auto& r : s->uploadedRanges)
                if (physical >= r.first && uint64_t(physical) + size <= uint64_t(r.first) + r.second) return;
            if (size > (32u << 20))
            {
                static bool warned = false;
                if (!warned) LOGW("D3D12: vertex fetch of %u MB at %08X clamped to 32 MB", size >> 20, physical);
                warned = true;
                size = 32u << 20;
            }
            s->uploadedRanges.push_back({ physical, size });
            uint64_t off;
            uint8_t* p = UploadAlloc(size, 4, off);
            if (!p) return;
            memcpy(p, g_base + kPhysicalHeapBase + physical, size);
            Barrier(s->shared.Get(), s->sharedState, D3D12_RESOURCE_STATE_COPY_DEST);
            s->sharedState = D3D12_RESOURCE_STATE_COPY_DEST;
            s->list->CopyBufferRegion(s->shared.Get(), physical, s->upload[s->frame].Get(), off, size);
        }

        uint16_t Swap16(uint16_t v, uint32_t e) { return (e == 1 || e == 2) ? uint16_t((v >> 8) | (v << 8)) : v; }
        uint32_t Swap32(uint32_t v, uint32_t e)
        {
            if (e == 2) return __builtin_bswap32(v);
            if (e == 1) return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
            if (e == 3) return (v << 16) | (v >> 16);
            return v;
        }

        void Draw(uint32_t opcode, const uint32_t* d, uint32_t count)
        {
            if (s->recording && (s->uploadCursor > kUploadSize * 3 / 4 ||
                                 s->viewCursor + 4 * kTableSize > (s->frame + 1) * kViewDescriptorsPerFrame ||
                                 s->samplerCursor + 32 > (s->frame + 1) * kSamplerTables * 32))
                SubmitFrame(false);   // e.g. loading screens that draw a lot without presenting
            BeginFrame();
            uint32_t initiator = opcode == 0x22 ? (count > 1 ? d[1] : 0) : d[0];
            uint32_t prim = initiator & 0x3F;
            uint32_t source = (initiator >> 6) & 3;
            bool index32 = (initiator >> 11) & 1;
            uint32_t numIndices = initiator >> 16;
            uint32_t mode = Reg(RB_MODECONTROL) & 7;

            if (mode == 6) { Resolve(); return; }         // kCopy
            if (mode == 0 || numIndices == 0) return;     // kIgnore

            auto vsIt = s->shaders.find(s->activeVs), psIt = s->shaders.find(s->activePs);
            if (vsIt == s->shaders.end() || psIt == s->shaders.end() || !vsIt->second->Ready() || !psIt->second->Ready()) { { s->skipped++; s->frameSkipped++; } return; }
            Shader& vs = *vsIt->second;
            Shader& ps = *psIt->second;

            // ---- render targets
            uint32_t surface = Reg(RB_SURFACE_INFO);
            // Multisampled passes (the game clears EDRAM with 4x MSAA at half resolution) cover
            // the same EDRAM as a 1x surface of 2x the size: draw them scaled into the 1x target.
            uint32_t msaa = (surface >> 16) & 3;
            uint32_t msx = msaa == 2 ? 2 : 1, msy = msaa >= 1 ? 2 : 1;
            uint32_t pitch = std::max<uint32_t>((surface & 0x3FFF) * msx, 16);
            uint32_t br = Reg(PA_SC_WINDOW_SCISSOR_BR);
            uint32_t height = std::max<uint32_t>(((br >> 16) & 0x7FFF) * msy, 16);
            height = std::min<uint32_t>(std::max<uint32_t>(height, 16), 4096);
            RenderTarget* rts[4] = {};
            DXGI_FORMAT formats[4] = {};
            uint32_t rtCount = 0;
            uint32_t psMask = ps.info.colorTargetMask ? ps.info.colorTargetMask : 1;
            if (mode == 5) psMask = 0;                    // kDepth: depth only
            for (uint32_t i = 0; i < 4; i++)
            {
                if (!(psMask & (1u << i))) break;
                uint32_t info = Reg(i == 0 ? RB_COLOR_INFO : RB_COLOR1_INFO + (i - 1));
                rts[i] = GetRenderTarget(info & 0xFFF, (info >> 16) & 15, pitch, height, false);
                if (!rts[i]) return;
                Transition(rts[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
                formats[i] = rts[i]->format;
                rtCount = i + 1;
            }
            uint32_t depthInfo = Reg(RB_DEPTH_INFO);
            bool useDepth = (Reg(RB_DEPTHCONTROL) & 6) != 0 && mode != 0;
            RenderTarget* ds = useDepth ? GetRenderTarget(depthInfo & 0xFFF, 0, pitch, height, true) : nullptr;
            D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4];
            for (uint32_t i = 0; i < rtCount; i++) rtvs[i] = rts[i]->rtv;
            s->list->OMSetRenderTargets(rtCount, rtvs, FALSE, ds ? &ds->rtv : nullptr);
            if (rtCount) s->lastColor = rts[0];

            // ---- primitive & indices
            bool rectList = prim == kRectangleList;
            D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            D3D12_PRIMITIVE_TOPOLOGY_TYPE topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            switch (prim)
            {
            case kPointList: topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT; break;
            case kLineList: topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST; topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
            case kLineStrip: topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
            case kTriangleStrip: topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
            case kTriangleList: case kRectangleList: case kTriangleFan: case kQuadList: break;
            default: { s->skipped++; s->frameSkipped++; } return;
            }

            std::vector<uint32_t> indices;
            bool indexed = source == 0 || source == 1;
            if (source == 0 && opcode == 0x22 && count >= 4)
            {
                uint32_t base = d[2];
                uint32_t endian = d[3] >> 30;
                uint32_t a = GpuPhysToGuest(base & ~1u);
                indices.resize(numIndices);
                for (uint32_t i = 0; i < numIndices; i++)
                    indices[i] = index32 ? Swap32(*(uint32_t*)Host(a + i * 4), endian) : Swap16(*(uint16_t*)Host(a + i * 2), endian);
            }
            else if (source == 1)
            {
                // immediate indices follow the initiator (16-bit pairs)
                uint32_t first = opcode == 0x22 ? 2 : 1;
                for (uint32_t i = 0; i < numIndices; i++)
                {
                    uint32_t w = (first + (index32 ? i : i / 2) < count) ? d[first + (index32 ? i : i / 2)] : 0;
                    indices.push_back(index32 ? w : ((i & 1) ? (w >> 16) : (w & 0xFFFF)));
                }
            }
            if (!indexed)
            {
                if (prim == kTriangleFan || prim == kQuadList)
                {
                    indices.resize(numIndices);
                    for (uint32_t i = 0; i < numIndices; i++) indices[i] = i;
                    indexed = true;
                }
            }
            if (prim == kTriangleFan && indexed)
            {
                std::vector<uint32_t> list;
                for (uint32_t i = 2; i < indices.size(); i++) { list.push_back(indices[0]); list.push_back(indices[i - 1]); list.push_back(indices[i]); }
                indices.swap(list);
            }
            else if (prim == kQuadList && indexed)
            {
                std::vector<uint32_t> list;
                for (uint32_t i = 0; i + 3 < indices.size(); i += 4)
                {
                    uint32_t q[6] = { indices[i], indices[i + 1], indices[i + 2], indices[i], indices[i + 2], indices[i + 3] };
                    list.insert(list.end(), q, q + 6);
                }
                indices.swap(list);
            }

            // ---- vertex data into the shared memory mirror
            std::vector<std::pair<uint32_t, uint32_t>> uploaded;
            for (auto& vf : vs.info.vertexFetches)
            {
                uint32_t d0 = Reg(SHADER_CONSTANT_FETCH_00_0 + vf.fetchSlot * 2);
                uint32_t d1 = Reg(SHADER_CONSTANT_FETCH_00_0 + vf.fetchSlot * 2 + 1);
                uint32_t addr = d0 & 0x1FFFFFFC;
                uint32_t size = ((d1 >> 2) & 0xFFFFFF) * 4;
                bool dup = false;
                for (auto& u : uploaded) if (u.first == addr && u.second == size) dup = true;
                if (dup) continue;
                uploaded.push_back({ addr, size });
                UploadShared(addr, size);
            }
            if (s->sharedState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            {
                Barrier(s->shared.Get(), s->sharedState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                s->sharedState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }

            // ---- descriptors: t0 shared memory, textures
            float4 texSize[32] = {};
            D3D12_CPU_DESCRIPTOR_HANDLE table[kTableSize];
            table[0] = s->sharedSrv;
            for (uint32_t i = 1; i < kTableSize; i++) table[i] = i <= 32 ? s->nullSrv2d : i <= 64 ? s->nullSrv3d : s->nullSrvCube;
            uint32_t samplerSlots = 0;
            for (Shader* sh : { &vs, &ps })
            {
                for (auto& tf : sh->info.textures)
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE srv;
                    if (GetTextureSrv(tf.slot, tf.dimension, srv, &texSize[tf.slot]))
                    {
                        uint32_t index = tf.dimension == 3 ? 65 + tf.slot : tf.dimension == 2 ? 33 + tf.slot : 1 + tf.slot;
                        table[index] = srv;
                    }
                    samplerSlots |= 1u << tf.slot;
                }
            }
            if (s->viewCursor + kTableSize > (s->frame + 1) * kViewDescriptorsPerFrame) { { s->skipped++; s->frameSkipped++; } return; }
            D3D12_CPU_DESCRIPTOR_HANDLE dst = s->viewHeap->GetCPUDescriptorHandleForHeapStart();
            dst.ptr += size_t(s->viewCursor) * s->viewSize;
            D3D12_GPU_DESCRIPTOR_HANDLE gpuTable = s->viewHeap->GetGPUDescriptorHandleForHeapStart();
            gpuTable.ptr += uint64_t(s->viewCursor) * s->viewSize;
            UINT ones[kTableSize];
            for (auto& o : ones) o = 1;
            UINT total = kTableSize;
            s->device->CopyDescriptors(1, &dst, &total, kTableSize, table, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            s->viewCursor += kTableSize;

            // samplers: one table of 32 per unique combination
            D3D12_CPU_DESCRIPTOR_HANDLE samplers[32];
            uint64_t samplerKey = 0;
            for (uint32_t i = 0; i < 32; i++)
            {
                samplers[i] = (samplerSlots & (1u << i)) ? GetSampler(i) : GetSampler(0);
                samplerKey = Hash(&samplers[i].ptr, sizeof(samplers[i].ptr), samplerKey);
            }
            uint32_t tableStart;
            auto st = s->samplerTables.find(samplerKey);
            if (st != s->samplerTables.end()) tableStart = st->second;
            else
            {
                if (s->samplerCursor + 32 > (s->frame + 1) * kSamplerTables * 32) s->samplerCursor = s->frame * kSamplerTables * 32;
                tableStart = s->samplerCursor;
                s->samplerCursor += 32;
                D3D12_CPU_DESCRIPTOR_HANDLE sd = s->samplerHeap->GetCPUDescriptorHandleForHeapStart();
                sd.ptr += size_t(tableStart) * s->samplerSize;
                UINT n32 = 32;
                s->device->CopyDescriptors(1, &sd, &n32, 32, samplers, ones, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                s->samplerTables[samplerKey] = tableStart;
            }
            D3D12_GPU_DESCRIPTOR_HANDLE gpuSamplers = s->samplerHeap->GetGPUDescriptorHandleForHeapStart();
            gpuSamplers.ptr += uint64_t(tableStart) * s->samplerSize;

            // ---- constants
            float vsConsts[1024], psConsts[1024];
            for (uint32_t i = 0; i < 1024; i++)
            {
                vsConsts[i] = RegF(SHADER_CONSTANT_000_X + i);
                psConsts[i] = RegF(SHADER_CONSTANT_000_X + 1024 + i);
            }
            uint32_t boolLoop[40];
            for (uint32_t i = 0; i < 40; i++) boolLoop[i] = Reg(SHADER_CONSTANT_BOOL_000_031 + i);
            uint32_t fetch[192];
            for (uint32_t i = 0; i < 192; i++) fetch[i] = Reg(SHADER_CONSTANT_FETCH_00_0 + i);

            struct System
            {
                float ndcScale[4], ndcOffset[4];
                uint32_t flags[4];
                float4 texSize[32];
            } sys{};
            uint32_t vte = Reg(PA_CL_VTE_CNTL);
            float xs = (vte & 1) ? RegF(PA_CL_VPORT_XSCALE) : 1.0f, xo = (vte & 2) ? RegF(PA_CL_VPORT_XOFFSET) : 0.0f;
            float ys = (vte & 4) ? RegF(PA_CL_VPORT_YSCALE) : 1.0f, yo = (vte & 8) ? RegF(PA_CL_VPORT_YOFFSET) : 0.0f;
            float zs = (vte & 16) ? RegF(PA_CL_VPORT_ZSCALE) : 1.0f, zo = (vte & 32) ? RegF(PA_CL_VPORT_ZOFFSET) : 0.0f;
            uint32_t windowOffset = Reg(PA_SC_WINDOW_OFFSET);
            float wox = float(int32_t(windowOffset << 17) >> 17) * msx, woy = float(int32_t(windowOffset << 1) >> 17) * msy;
            float rtW = float(rtCount ? rts[0]->width : pitch), rtH = float(rtCount ? rts[0]->height : height);
            D3D12_VIEWPORT vp{ 0, 0, rtW, rtH, 0.0f, 1.0f };
            bool screenSpace = (vte & (1 << 8)) != 0;
            if (screenSpace || !(vte & 3))
            {
                // positions are already in pixels: map to NDC of the whole target
                sys.ndcScale[0] = 2.0f * msx / rtW; sys.ndcOffset[0] = -1.0f + 2.0f * wox / rtW;
                sys.ndcScale[1] = -2.0f * msy / rtH; sys.ndcOffset[1] = 1.0f - 2.0f * woy / rtH;
                if (!screenSpace) { sys.ndcScale[0] = 1.0f; sys.ndcOffset[0] = 0.0f; sys.ndcScale[1] = 1.0f; sys.ndcOffset[1] = 0.0f; }
            }
            else
            {
                vp.TopLeftX = (xo - std::fabs(xs)) * msx + wox;
                vp.Width = 2.0f * std::fabs(xs) * msx;
                vp.TopLeftY = (yo - std::fabs(ys)) * msy + woy;
                vp.Height = 2.0f * std::fabs(ys) * msy;
                sys.ndcScale[0] = xs < 0 ? -1.0f : 1.0f;
                sys.ndcScale[1] = ys < 0 ? 1.0f : -1.0f;
            }
            sys.ndcScale[2] = 1.0f;
            // The game renders with reversed depth (z scale -1, offset 1, GREATER test): the
            // viewport range is stored low-to-high, so mirror z in the position instead.
            if (zs < 0.0f) { sys.ndcScale[2] = -1.0f; sys.ndcOffset[2] = 1.0f; }
            vp.MinDepth = std::clamp(zo, 0.0f, 1.0f);
            vp.MaxDepth = std::clamp(zo + zs, 0.0f, 1.0f);
            if (vp.MaxDepth < vp.MinDepth) std::swap(vp.MinDepth, vp.MaxDepth);
            if (vp.Width < 1 || vp.Height < 1) { { s->skipped++; s->frameSkipped++; } return; }
            sys.flags[0] = Reg(VGT_INDX_OFFSET);
            // ps_param_gen: SQ_PROGRAM_CNTL bit 18 enables it, SQ_CONTEXT_MISC bits 8-15 pick the
            // register (post-process passes read the pixel position from it)
            uint32_t misc = Reg(SQ_CONTEXT_MISC);
            sys.flags[1] = (Reg(SQ_PROGRAM_CNTL) & (1u << 18)) ? ((misc >> 8) & 0xFF) : 0xFFFFFFFF;
            memcpy(sys.texSize, texSize, sizeof(texSize));

            uint32_t tl = Reg(PA_SC_WINDOW_SCISSOR_TL);
            D3D12_RECT sc{ LONG((tl & 0x7FFF) * msx), LONG(((tl >> 16) & 0x7FFF) * msy), LONG((br & 0x7FFF) * msx), LONG(((br >> 16) & 0x7FFF) * msy) };
            if (sc.right <= sc.left || sc.bottom <= sc.top) sc = { 0, 0, LONG(rtW), LONG(rtH) };

            ID3D12PipelineState* pso = GetPso(vs, ps, rectList, rectList ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : topoType, formats, rtCount, ds != nullptr);
            if (!pso) { { s->skipped++; s->frameSkipped++; } return; }

            D3D12_GPU_VIRTUAL_ADDRESS cb[5] = { UploadData(vsConsts, sizeof(vsConsts)), UploadData(psConsts, sizeof(psConsts)),
                                                UploadData(boolLoop, sizeof(boolLoop)), UploadData(fetch, sizeof(fetch)), UploadData(&sys, sizeof(sys)) };
            for (auto a : cb) if (!a) { { s->skipped++; s->frameSkipped++; } return; }
            s->list->SetPipelineState(pso);
            s->list->SetGraphicsRootSignature(s->root.Get());
            for (UINT i = 0; i < 5; i++) s->list->SetGraphicsRootConstantBufferView(i, cb[i]);
            s->list->SetGraphicsRootDescriptorTable(5, gpuTable);
            s->list->SetGraphicsRootDescriptorTable(6, gpuSamplers);
            s->list->RSSetViewports(1, &vp);
            s->list->RSSetScissorRects(1, &sc);
            float blendFactor[4] = { RegF(RB_BLEND_RED), RegF(RB_BLEND_GREEN), RegF(RB_BLEND_BLUE), RegF(RB_BLEND_ALPHA) };
            s->list->OMSetBlendFactor(blendFactor);
            s->list->IASetPrimitiveTopology(topology);

            if (indexed && !indices.empty())
            {
                D3D12_INDEX_BUFFER_VIEW ib{};
                ib.BufferLocation = UploadData(indices.data(), indices.size() * 4, 4);
                if (!ib.BufferLocation) return;
                ib.SizeInBytes = UINT(indices.size() * 4);
                ib.Format = DXGI_FORMAT_R32_UINT;
                s->list->IASetIndexBuffer(&ib);
                s->list->DrawIndexedInstanced(UINT(indices.size()), 1, 0, 0, 0);
            }
            else
                s->list->DrawInstanced(numIndices, 1, 0, 0);
            s->draws++;
            s->frameDraws++;
        }

        // The GPU dropped the device: report what DRED knows (last GPU commands, page fault) and stop
        // drawing. The game keeps running (sound, input); the picture stays black.
        void DeviceLost()
        {
            if (s->lost) return;
            s->lost = true;
            LOGE("D3D12: the graphics device was removed (reason 0x%08X) - rendering stops, the game keeps running",
                 unsigned(s->device->GetDeviceRemovedReason()));
            CollectDebugMessages();
#ifdef _WIN32
            ComPtr<IUnknown> unk;
            dred::IData* data = nullptr;
            if (SUCCEEDED(s->device->QueryInterface(dred::kIID, reinterpret_cast<void**>(&data))) && data)
            {
                dred::BreadcrumbsOutput bo{};
                if (SUCCEEDED(data->GetAutoBreadcrumbsOutput(&bo)))
                {
                    int lists = 0;
                    for (const dred::BreadcrumbNode* n = bo.head; n && lists < 8; n = n->next, lists++)
                    {
                        UINT32 done = n->lastValue ? *n->lastValue : 0;
                        LOGE("D3D12 DRED: command list %s: %u of %u operations completed", n->listNameA ? n->listNameA : "?", done, n->count);
                        if (done >= n->count) continue;
                        UINT32 from = done > 6 ? done - 6 : 0, to = std::min(n->count, done + 4);
                        for (UINT32 i = from; i < to; i++)
                            LOGE("D3D12 DRED:   %s op %u: %s", i == done ? ">>" : "  ", i, n->history ? dred::OpName(n->history[i]) : "?");
                    }
                }
                dred::PageFaultOutput pf{};
                if (SUCCEEDED(data->GetPageFaultAllocationOutput(&pf)) && pf.va)
                {
                    LOGE("D3D12 DRED: GPU page fault at %016llX", (unsigned long long)pf.va);
                    for (const dred::AllocationNode* a = pf.existing; a; a = a->next) LOGE("D3D12 DRED:   live: %s", a->nameA ? a->nameA : "?");
                    for (const dred::AllocationNode* a = pf.recentFreed; a; a = a->next) LOGE("D3D12 DRED:   recently freed: %s", a->nameA ? a->nameA : "?");
                }
                else LOGE("D3D12 DRED: no page fault recorded");
                data->Release();
            }
            else LOGW("D3D12 DRED: not available on this system");
            if (s->hwnd) SetWindowTextW(s->hwnd, L"projectwolf - Grafikgeraet verloren (Device removed), siehe projectwolf.log");
#endif
            LogFlush();
        }

        // Closes and executes the current command list; the next draw starts a new one.
        void SubmitFrame(bool present)
        {
            if (!s->recording) return;
            // A list that recorded an invalid call fails to close; executing it would remove the device.
            HRESULT closed = s->list->Close();
            if (FAILED(closed))
            {
                static int reported = 0;
                if (reported++ < 10)
                    LOGE("D3D12: command list rejected (Close 0x%08X) - frame dropped (%u draws, %u resolves); please send this log",
                         unsigned(closed), s->frameDraws, s->frameResolves);
                CollectDebugMessages();
                // a list whose Close failed cannot be reset: make a new one (the allocator was not executed)
                s->list.Reset();
                if (SUCCEEDED(s->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->allocators[s->frame].Get(), nullptr,
                                                           IID_PPV_ARGS(&s->list))))
                {
                    Name(s->list.Get(), "projectwolf frame");
                    s->list->Close();
                }
            }
            else
            {
                ID3D12CommandList* lists[] = { s->list.Get() };
                s->queue->ExecuteCommandLists(1, lists);
            }
            if (present)
            {
                HRESULT hr = s->swapchain->Present(0, 0);
                if (FAILED(hr) && !s->lost)
                {
                    LOGE("D3D12: Present failed (0x%08X, device removed reason 0x%08X)", unsigned(hr), unsigned(s->device->GetDeviceRemovedReason()));
                    if (FAILED(s->device->GetDeviceRemovedReason())) DeviceLost();
                }
            }
            s->fenceValues[s->frame] = s->nextFence++;
            s->queue->Signal(s->fence.Get(), s->fenceValues[s->frame]);
            s->frame = (s->frame + 1) % kFrames;
            s->recording = false;
        }

        void EvictTextures()
        {
            for (auto it = s->textures.begin(); it != s->textures.end();)
            {
                if (it->second.lastUseFrame + 600 < s->frameNumber)
                {
                    s->graveyard[s->frame].push_back(it->second.res);
                    s->freeViews.push_back(it->second.srv);
                    it = s->textures.erase(it);
                }
                else ++it;
            }
        }

        void CreateBackbufferViews()
        {
            for (uint32_t i = 0; i < 2; i++)
            {
                s->swapchain->GetBuffer(i, IID_PPV_ARGS(&s->backbuffers[i]));
                D3D12_CPU_DESCRIPTOR_HANDLE h = s->rtvHeap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += size_t(i) * s->rtvSize;
                s->device->CreateRenderTargetView(s->backbuffers[i].Get(), nullptr, h);
            }
        }

        // The back buffer follows the window size, so the picture and the overlay are never stretched.
        void ResizeIfNeeded()
        {
            RECT rc{};
            if (!GetClientRect(s->hwnd, &rc)) return;
            uint32_t w = uint32_t(rc.right - rc.left), h = uint32_t(rc.bottom - rc.top);
            if (w < 16 || h < 16 || (w == s->bbWidth && h == s->bbHeight)) return;
            WaitIdle();
            for (auto& b : s->backbuffers) b.Reset();
            HRESULT hr = s->swapchain->ResizeBuffers(2, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
            if (FAILED(hr)) LOGW("D3D12: ResizeBuffers %ux%u failed (0x%08X)", w, h, unsigned(hr));
            else { s->bbWidth = w; s->bbHeight = h; }
            CreateBackbufferViews();
        }

        void CollectDebugMessages()
        {
#ifdef _WIN32
            if (!s->infoQueue) return;
            UINT64 n = s->infoQueue->GetNumStoredMessages();
            for (UINT64 i = 0; i < n && i < 64; i++)
            {
                SIZE_T size = 0;
                s->infoQueue->GetMessage(i, nullptr, &size);
                std::vector<uint8_t> buffer(size);
                auto* m = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
                if (FAILED(s->infoQueue->GetMessage(i, m, &size))) continue;
                std::string text(m->pDescription, m->DescriptionByteLength ? m->DescriptionByteLength - 1 : 0);
                static int logged = 0;
                if (m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && logged < 400)
                {
                    logged++;
                    LOGW("D3D12 debug %s #%d: %s", m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "ERROR" : "warning", int(m->ID), text.c_str());
                }
                s->stats.debugMessages.push_back(std::move(text));
                if (s->stats.debugMessages.size() > 300) s->stats.debugMessages.erase(s->stats.debugMessages.begin());
            }
            s->infoQueue->ClearStoredMessages();
#endif
        }

        void UpdateStats()
        {
            Stats& st = s->stats;
            LARGE_INTEGER now, freq;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            if (s->lastPresentTicks)
            {
                double frameMs = double(now.QuadPart - s->lastPresentTicks) * 1000.0 / double(freq.QuadPart);
                if (frameMs > 1500)
                    LOGW("D3D12: slow frame %.0f ms (%u draws, %.0f ms shaders, %.0f ms pipelines, %.0f ms textures so far in this period)",
                         frameMs, s->frameDraws, s->compileUs.load() / 1000.0, s->psoUs.load() / 1000.0, s->textureMs);
                st.frameMs[st.historyPos] = float(frameMs);
                st.historyPos = (st.historyPos + 1) % Stats::kHistory;
            }
            s->lastPresentTicks = uint64_t(now.QuadPart);
            st.frame = s->frameNumber;
            st.lastDraws = s->frameDraws;
            st.lastSkipped = s->frameSkipped;
            st.lastResolves = s->frameResolves;
            st.totalDraws = s->draws;
            st.totalSkipped = s->skipped;
            st.totalResolves = s->resolves;
            s->frameDraws = s->frameSkipped = s->frameResolves = 0;
            st.shaders = s->shaders.size();
            st.shadersFailed = 0;
            for (auto& [h, sh] : s->shaders) if (sh->state.load() == 2) st.shadersFailed++;
            st.cacheHits = s->cacheHitsA;
            st.compiled = s->compiledA;
            st.compileFailures = s->compileFailuresA;
            st.psosFailed = s->psosFailedA;
            st.pendingJobs = uint32_t(std::max(0, s->worker.pending.load()));
            st.psos = s->psos.size();
            st.textures = s->textures.size();
            st.renderTargets = s->renderTargets.size();
            st.resolvedTextures = s->resolved.size();
            st.cpuViews = s->cpuViewCount - uint32_t(s->freeViews.size());
            st.viewDescriptorsThisFrame = s->viewCursor - s->frame * kViewDescriptorsPerFrame;
            st.uploadBytesThisFrame = s->uploadCursor;
            st.backbufferWidth = s->bbWidth;
            st.backbufferHeight = s->bbHeight;
#ifdef _WIN32
            if (s->adapter && s->frameNumber % 30 == 0)
            {
                DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
                if (SUCCEEDED(s->adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)))
                {
                    st.vramUsage = mi.CurrentUsage;
                    st.vramBudget = mi.Budget;
                }
            }
#endif
            CollectDebugMessages();
        }

        void Present(uint32_t frontbuffer)
        {
            BeginFrame();
            ResizeIfNeeded();
            uint32_t index = s->swapchain->GetCurrentBackBufferIndex();
            ID3D12Resource* back = s->backbuffers[index].Get();

            ID3D12Resource* source = nullptr;
            uint32_t sw = 0, sh = 0;
            D3D12_RESOURCE_STATES sourceState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            auto it = s->resolved.find(frontbuffer & 0x1FFFFFFF);
            RenderTarget* rt = nullptr;
            if (it != s->resolved.end()) { source = it->second.res.Get(); sw = it->second.width; sh = it->second.height; }
            else if (s->lastColor) { rt = s->lastColor; source = rt->res.Get(); sw = rt->width; sh = rt->height; sourceState = rt->state; }

            Barrier(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE backRtv = s->rtvHeap->GetCPUDescriptorHandleForHeapStart();
            backRtv.ptr += size_t(index) * s->rtvSize;
            float black[4] = { 0, 0, 0, 1 };
            s->list->ClearRenderTargetView(backRtv, black, 0, nullptr);
            if (source && s->blitPso && s->viewCursor + 1 <= (s->frame + 1) * kViewDescriptorsPerFrame)
            {
                // copy the source SRV into the shader visible heap and draw a full screen triangle
                D3D12_CPU_DESCRIPTOR_HANDLE srcSrv = it != s->resolved.end() ? it->second.srv : rt->srv;
                D3D12_CPU_DESCRIPTOR_HANDLE dst = s->viewHeap->GetCPUDescriptorHandleForHeapStart();
                dst.ptr += size_t(s->viewCursor) * s->viewSize;
                D3D12_GPU_DESCRIPTOR_HANDLE gpu = s->viewHeap->GetGPUDescriptorHandleForHeapStart();
                gpu.ptr += uint64_t(s->viewCursor) * s->viewSize;
                s->viewCursor++;
                s->device->CopyDescriptorsSimple(1, dst, srcSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                Barrier(source, sourceState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                s->list->OMSetRenderTargets(1, &backRtv, FALSE, nullptr);
                s->list->SetGraphicsRootSignature(s->blitRoot.Get());
                s->list->SetPipelineState(s->blitPso.Get());
                s->list->SetGraphicsRootDescriptorTable(0, gpu);
                // the guest front buffer is the top-left 1280x720 of the source
                uint32_t srcW = std::min<uint32_t>(sw, 1280), srcH = std::min<uint32_t>(sh, 720);
                float scale[4] = { float(srcW) / float(sw), float(srcH) / float(sh), 0, 0 };
                s->list->SetGraphicsRoot32BitConstants(1, 4, scale, 0);
                float bw = float(s->bbWidth), bh = float(s->bbHeight);
                D3D12_VIEWPORT vp{ 0, 0, bw, bh, 0, 1 };
                if (s->stats.options.keepAspect)
                {
                    float k = std::min(bw / float(srcW), bh / float(srcH));
                    vp.Width = std::floor(float(srcW) * k);
                    vp.Height = std::floor(float(srcH) * k);
                    vp.TopLeftX = std::floor((bw - vp.Width) * 0.5f);
                    vp.TopLeftY = std::floor((bh - vp.Height) * 0.5f);
                }
                D3D12_RECT sc{ 0, 0, LONG(s->bbWidth), LONG(s->bbHeight) };
                s->list->RSSetViewports(1, &vp);
                s->list->RSSetScissorRects(1, &sc);
                s->list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                s->list->DrawInstanced(3, 1, 0, 0);
                Barrier(source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, sourceState);
                s->list->SetGraphicsRootSignature(s->root.Get());
            }
            UpdateStats();
#ifdef _WIN32
            if (overlay::IsVisible())
            {
                s->list->OMSetRenderTargets(1, &backRtv, FALSE, nullptr);
                overlay::Render(s->list.Get(), backRtv, s->bbWidth, s->bbHeight);
            }
#endif
            Barrier(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            SubmitFrame(true);

            s->frameNumber++;
            if (s->frameNumber % 300 == 0)
                LOGI("D3D12: %.0f ms compiling shaders, %.0f ms creating pipelines, %.0f ms converting textures since the last report",
                     s->compileUs.exchange(0) / 1000.0, s->psoUs.exchange(0) / 1000.0, s->textureMs);
            if (s->frameNumber % 300 == 0) s->textureMs = 0;
            if (s->frameNumber % 300 == 0)
                LOGI("D3D12: frame %llu, %llu draws, %llu skipped, %zu shaders, %zu pipelines, %zu textures, %zu render targets, %d background jobs",
                     (unsigned long long)s->frameNumber, (unsigned long long)s->draws, (unsigned long long)s->skipped,
                     s->shaders.size(), s->psos.size(), s->textures.size(), s->renderTargets.size(), s->worker.pending.load());
            if (s->frameNumber % 120 == 0) EvictTextures();
        }
    }

    // ------------------------------------------------------------------ public API

    static bool InitImpl(void* hwnd, const std::string& cacheDir)
    {
        s = new State();
        s->hwnd = static_cast<HWND>(hwnd);
        s->cacheDir = cacheDir;

        if (getenv("WOLF_D3D12_DEBUG"))
        {
            ComPtr<ID3D12Debug> dbg;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        }
#ifdef _WIN32
        if (!getenv("WOLF_NO_DRED"))
        {
            // DRED: if the GPU drops the device, the log names the last GPU command and faulting resource
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings))))
            {
                dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                LOGI("D3D12: DRED enabled (WOLF_NO_DRED=1 turns it off)");
            }
        }
#endif
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&s->factory)))) { LOGE("D3D12: no DXGI factory"); return false; }
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s->device)))) { LOGE("D3D12: no device"); return false; }

        D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT };
        s->device->CreateCommandQueue(&qd, IID_PPV_ARGS(&s->queue));
        for (auto& a : s->allocators) s->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        s->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->allocators[0].Get(), nullptr, IID_PPV_ARGS(&s->list));
        Name(s->list.Get(), "projectwolf frame");
        s->list->Close();
        s->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->fence));
        s->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        RECT client{};
        GetClientRect(s->hwnd, &client);
        s->bbWidth = std::max<uint32_t>(uint32_t(client.right - client.left), 16);
        s->bbHeight = std::max<uint32_t>(uint32_t(client.bottom - client.top), 16);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = s->bbWidth;
        sd.Height = s->bbHeight;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_STRETCH;
        ComPtr<IDXGISwapChain1> sc1;
        if (FAILED(s->factory->CreateSwapChainForHwnd(s->queue.Get(), s->hwnd, &sd, nullptr, nullptr, &sc1))) { LOGE("D3D12: no swap chain"); return false; }
        sc1.As(&s->swapchain);
        s->factory->MakeWindowAssociation(s->hwnd, DXGI_MWA_NO_ALT_ENTER);

#ifdef _WIN32
        // adapter info for the overlay
        {
            LUID luid = s->device->GetAdapterLuid();
            ComPtr<IDXGIFactory4> f4;
            if (SUCCEEDED(s->factory.As(&f4))) f4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&s->adapter));
            if (s->adapter)
            {
                DXGI_ADAPTER_DESC2 ad{};
                s->adapter->GetDesc2(&ad);
                char name[256] = {};
                WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
                s->stats.adapter = name;
                s->stats.dedicatedVram = ad.DedicatedVideoMemory;
                LOGI("D3D12 adapter: %s (%llu MB)", name, (unsigned long long)(ad.DedicatedVideoMemory >> 20));
            }
            s->stats.debugLayer = getenv("WOLF_D3D12_DEBUG") != nullptr;
            if (s->stats.debugLayer) s->device.As(&s->infoQueue);
            s->stats.cacheDir = s->cacheDir;
        }
#endif

        auto heap = [](D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& h) {
            D3D12_DESCRIPTOR_HEAP_DESC d{ t, n, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE };
            return SUCCEEDED(s->device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)));
        };
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1024, false, s->rtvHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 256, false, s->dsvHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kCpuViews, false, s->cpuViewHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewDescriptorsPerFrame * kFrames + kOverlayDescriptors, true, s->viewHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerTables * 32 * kFrames, true, s->samplerHeap);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1024, false, s->cpuSamplerHeap);
        s->rtvSize = s->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        s->dsvSize = s->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        s->viewSize = s->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        s->samplerSize = s->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

        // root signature: b0 VS consts, b0 PS consts, b1, b2, b3, SRV table (t0-t96), sampler table (s0-s31)
        D3D12_DESCRIPTOR_RANGE srvRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kTableSize, 0, 0, 0 };
        D3D12_DESCRIPTOR_RANGE samplerRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 32, 0, 0, 0 };
        D3D12_ROOT_PARAMETER params[7]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].Descriptor.ShaderRegister = 0;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        for (int i = 2; i <= 4; i++)
        {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[i].Descriptor.ShaderRegister = UINT(i - 1);
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[5].DescriptorTable = { 1, &srvRange };
        params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[6].DescriptorTable = { 1, &samplerRange };
        params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{ 7, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> rootBlob, rootErr;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &rootErr)) ||
            FAILED(s->device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&s->root))))
        {
            LOGE("D3D12: root signature failed: %s", rootErr ? (const char*)rootErr->GetBufferPointer() : "");
            return false;
        }

        // shared memory mirror + upload buffers
        D3D12_HEAP_PROPERTIES def{ D3D12_HEAP_TYPE_DEFAULT }, up{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kSharedSize;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s->device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s->shared))))
        {
            LOGE("D3D12: could not allocate the 512 MB shared memory buffer");
            return false;
        }
        bd.Width = kUploadSize;
        for (uint32_t i = 0; i < kFrames; i++)
        {
            s->device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&s->upload[i]));
            D3D12_RANGE none{ 0, 0 };
            s->upload[i]->Map(0, &none, reinterpret_cast<void**>(&s->uploadPtr[i]));
        }
        {
            D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK };
            D3D12_RESOURCE_DESC rd = bd;
            rd.Width = kReadbackSize;
            for (uint32_t i = 0; i < kFrames; i++)
                if (SUCCEEDED(s->device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s->readback[i]))))
                    s->readback[i]->Map(0, nullptr, reinterpret_cast<void**>(&s->readbackPtr[i]));
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.Buffer.NumElements = UINT(kSharedSize / 4);
        raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        s->sharedSrv = CpuView();
        s->device->CreateShaderResourceView(s->shared.Get(), &raw, s->sharedSrv);
        D3D12_SHADER_RESOURCE_VIEW_DESC nd{};
        nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nd.Texture2D.MipLevels = 1;
        s->nullSrv2d = CpuView();
        s->device->CreateShaderResourceView(nullptr, &nd, s->nullSrv2d);
        nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        nd.Texture3D.MipLevels = 1;
        s->nullSrv3d = CpuView();
        s->device->CreateShaderResourceView(nullptr, &nd, s->nullSrv3d);
        nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        nd.TextureCube.MipLevels = 1;
        s->nullSrvCube = CpuView();
        s->device->CreateShaderResourceView(nullptr, &nd, s->nullSrvCube);

        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        if (compiler)
        {
            s->compile = reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile"));
            s->createBlob = reinterpret_cast<decltype(s->createBlob)>(GetProcAddress(compiler, "D3DCreateBlob"));
        }
        if (!s->compile) LOGW("D3D12: d3dcompiler_47.dll not found, only cached shaders can be used");
        s->rectGs = CompileHlsl(kRectListGs, "gs_5_0", "main");
        {
            unsigned cores = std::thread::hardware_concurrency();
            unsigned workers = cores > 4 ? 3 : cores > 2 ? 2 : 1;
            s->worker.Start(workers);
            LOGI("D3D12: %u background compile threads", workers);
        }

        // back buffer views and the present blit
        CreateBackbufferViews();
        {
            D3D12_DESCRIPTOR_RANGE r{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
            D3D12_ROOT_PARAMETER p[2]{};
            p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[0].DescriptorTable = { 1, &r };
            p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p[1].Constants = { 0, 0, 4 };
            p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC ss{};
            ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            ss.MaxLOD = D3D12_FLOAT32_MAX;
            ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC d{ 2, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE };
            ComPtr<ID3DBlob> b, e;
            if (SUCCEEDED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)))
                s->device->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&s->blitRoot));
            const char* blitSrc =
                "Texture2D t : register(t0); SamplerState smp : register(s0); cbuffer C : register(b0) { float4 scale; };\n"
                "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
                "V vs(uint id : SV_VertexID) { V v; float2 uv = float2((id << 1) & 2, id & 2); v.uv = uv; v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return v; }\n"
                "float4 ps(V v) : SV_Target { return float4(t.Sample(smp, v.uv * scale.xy).rgb, 1); }\n";
            ComPtr<ID3DBlob> bvs = CompileHlsl(blitSrc, "vs_5_0", "vs"), bps = CompileHlsl(blitSrc, "ps_5_0", "ps");
            if (bvs && bps && s->blitRoot)
            {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = s->blitRoot.Get();
                pd.VS = { bvs->GetBufferPointer(), bvs->GetBufferSize() };
                pd.PS = { bps->GetBufferPointer(), bps->GetBufferSize() };
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
                pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
                pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
                pd.SampleMask = UINT_MAX;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                pd.SampleDesc.Count = 1;
                s->device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&s->blitPso));
            }
            if (!s->blitPso) LOGW("D3D12: present blit pipeline missing");
            const char* depthSrc =
                "Texture2D<float> t : register(t0);\n"
                "float4 vs(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
                "float ps(float4 pos : SV_Position) : SV_Target { return t.Load(int3(pos.xy, 0)); }\n";
            ComPtr<ID3DBlob> dvs = CompileHlsl(depthSrc, "vs_5_0", "vs"), dps = CompileHlsl(depthSrc, "ps_5_0", "ps");
            if (dvs && dps && s->blitRoot)
            {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = s->blitRoot.Get();
                pd.VS = { dvs->GetBufferPointer(), dvs->GetBufferSize() };
                pd.PS = { dps->GetBufferPointer(), dps->GetBufferSize() };
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
                pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
                pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
                pd.SampleMask = UINT_MAX;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
                pd.SampleDesc.Count = 1;
                s->device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&s->depthCopyPso));
            }
            if (!s->depthCopyPso) LOGW("D3D12: depth copy pipeline missing");
        }

        LOGI("D3D12 renderer ready (%ux%u)", s->bbWidth, s->bbHeight);

#ifdef _WIN32
        if (!overlay::g_disabled)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = s->viewHeap->GetCPUDescriptorHandleForHeapStart();
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = s->viewHeap->GetGPUDescriptorHandleForHeapStart();
            cpu.ptr += size_t(kViewDescriptorsPerFrame) * kFrames * s->viewSize;
            gpu.ptr += uint64_t(kViewDescriptorsPerFrame) * kFrames * s->viewSize;
            overlay::InitInfo oi;
            oi.hwnd = s->hwnd;
            oi.device = s->device.Get();
            oi.queue = s->queue.Get();
            oi.heap = s->viewHeap.Get();
            oi.firstCpu = cpu;
            oi.firstGpu = gpu;
            oi.descriptorSize = s->viewSize;
            oi.descriptorCount = kOverlayDescriptors;
            oi.framesInFlight = int(kFrames);
            oi.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            overlay::Init(oi);
        }
#endif
        return true;
    }

    bool Init(void* hwnd, const std::string& cacheDir)
    {
        if (InitImpl(hwnd, cacheDir)) return true;
        if (s) s->worker.Stop();
        delete s;
        s = nullptr;
        LOGW("D3D12 not available - falling back to the status window");
        return false;
    }

    void Shutdown()
    {
        if (!s) return;
        s->worker.Stop();
        WaitIdle();
#ifdef _WIN32
        overlay::Shutdown();
#else
        d3d12check::Summary();
#endif
        if (s->fenceEvent) CloseHandle(s->fenceEvent);
        delete s;
        s = nullptr;
    }

    bool IsActive() { return s != nullptr; }

    Stats* GetStats() { return s ? &s->stats : nullptr; }

    size_t ClearShaderCacheOnDisk()
    {
        if (!s) return 0;
        size_t removed = 0;
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(std::filesystem::u8path(s->cacheDir), ec))
        {
            auto ext = e.path().extension().string();
            if (ext == ".cso" || ext == ".hlsl")
                if (std::filesystem::remove(e.path(), ec)) removed++;
        }
        LOGI("Shader cache cleared (%zu files)", removed);
        return removed;
    }

    void LoadShaderD3D(uint32_t type, uint32_t address, uint32_t sizeDwords, const uint32_t* immediate)
    {
        if (s) LoadShader(type, address, sizeDwords, immediate);
    }

    void DrawD3D(uint32_t opcode, const uint32_t* packet, uint32_t count)
    {
        if (s && !s->lost) Draw(opcode, packet, count);
    }

    void PresentD3D(uint32_t frontbuffer)
    {
        if (s && !s->lost) Present(frontbuffer);
    }
}

#endif
