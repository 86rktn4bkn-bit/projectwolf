// D3D12 checker: a validating stand-in for D3D12/DXGI so the real renderer (renderer_d3d12.cpp)
// runs on Linux without a GPU. Nothing is drawn. Every call is checked against the rules whose
// violation removes the device on Windows (DXGI_ERROR_DEVICE_REMOVED / INVALID_CALL) or makes
// the GPU read garbage:
//   - resources and descriptor heaps released while a submitted command list still uses them
//   - command allocators reset while their commands are still executing
//   - command lists that recorded an invalid call (Close fails, ExecuteCommandLists removes the device)
//   - resource state tracking (barriers, copies, render targets, shader resources)
//   - descriptors: written, alive, in the bound heaps, not overwritten while the GPU may read them
//   - copies: subresources, boxes, footprints, alignment, formats
//   - pipeline state vs. bound render targets
// The GPU is modelled strictly: submitted work only completes when the CPU waits on a fence.
//
// Errors go to the log as "D3D12CHECK ..." (first occurrences of each kind with details and a
// host backtrace, then counts). Enabled on Linux with WOLF_D3D12CHECK=1.
#include "win_compat.h"
#include "stubs.h"
#include "../../core/log.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <execinfo.h>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace wolf::d3d12check
{
    void Summary();

    namespace
    {
        std::recursive_mutex g_lock;
        using Guard = std::lock_guard<std::recursive_mutex>;

        struct Fence;
        struct CommandList;

        // ---------------------------------------------------------------- global state
        struct Global
        {
            uint64_t nextSerial = 1;        // command list recording sessions
            uint64_t completedSerial = 0;   // every session <= this has finished on the "GPU"
            uint64_t lastSubmittedSerial = 0;
            uint64_t presents = 0;
            bool removed = false;
            HRESULT removedReason = S_OK;
            uint64_t nextResourceId = 1;
            uint64_t nextVa = 1ull << 40;
            std::map<uint64_t, struct Resource*> byVa;          // GPU VA base -> live resource
            std::unordered_map<uint64_t, struct Resource*> live;
            std::unordered_map<uint64_t, std::string> dead;     // released resource id -> description
            std::vector<struct DescHeap*> heaps;
            uint64_t defaultBytes = 0, peakDefaultBytes = 0;
            std::map<std::string, uint64_t> errors;
            uint64_t totalErrors = 0;
            CommandList* recording = nullptr;
            uint64_t recordingSerial = 0;
            std::set<uint64_t> submitted;   // executed sessions the "GPU" has not finished
            std::string context;            // last draw / copy, for messages
        };
        Global g;

        void Backtrace()
        {
            void* frames[24];
            int n = backtrace(frames, 24);
            char** names = backtrace_symbols(frames, n);
            for (int i = 2; i < n && i < 16; i++) LOGW("D3D12CHECK     %s", names ? names[i] : "?");
            free(names);
        }

        // Reports a problem. kind groups messages; the first few of each kind are shown in full.
        void Error(const char* kind, const char* fmt, ...)
        {
            char text[1024];
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(text, sizeof(text), fmt, ap);
            va_end(ap);
            uint64_t n = ++g.errors[kind];
            g.totalErrors++;
            if (n <= 6)
            {
                LOGE("D3D12CHECK %s (#%llu, frame %llu): %s | %s", kind, (unsigned long long)n, (unsigned long long)g.presents, text, g.context.c_str());
                if (n == 1) Backtrace();
            }
            else if ((n & (n - 1)) == 0)
                LOGW("D3D12CHECK %s happened %llu times", kind, (unsigned long long)n);
        }

        // Logged only: the run goes on so one test finds every problem. WOLF_D3D12CHECK_REMOVE=1
        // makes the stand-in report the removal to the renderer like Windows does.
        void Remove(const char* why)
        {
            if (!g.removed) LOGE("D3D12CHECK DEVICE REMOVED (DXGI_ERROR_INVALID_CALL on Windows): %s", why);
            g.removed = true;
            if (getenv("WOLF_D3D12CHECK_REMOVE")) g.removedReason = DXGI_ERROR_INVALID_CALL;
        }

        // A session is in flight while it is recorded (it will be executed) or executed and unfinished.
        bool InFlight(uint64_t serial)
        {
            if (!serial) return false;
            if (g.recording && serial == g.recordingSerial) return true;
            return g.submitted.count(serial) != 0;
        }

        // ---------------------------------------------------------------- formats
        struct FormatInfo { uint32_t bytes; uint32_t block; bool typeless; bool depth; };

        FormatInfo Info(DXGI_FORMAT f)
        {
            switch (f)
            {
            case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT:
            case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
                return { 4, 1, false, false };
            case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return { 4, 1, true, false };
            case DXGI_FORMAT_R24G8_TYPELESS: return { 4, 1, true, false };
            case DXGI_FORMAT_D24_UNORM_S8_UINT: return { 4, 1, false, true };
            case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return { 4, 1, false, false };
            case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
                return { 8, 1, false, false };
            case DXGI_FORMAT_R32G32B32A32_FLOAT: return { 16, 1, false, false };
            case DXGI_FORMAT_R8_UNORM: return { 1, 1, false, false };
            case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_FLOAT: return { 2, 1, false, false };
            case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC4_UNORM: return { 8, 4, false, false };
            case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC5_UNORM: return { 16, 4, false, false };
            case DXGI_FORMAT_UNKNOWN: return { 0, 1, false, false };
            default: return { 4, 1, false, false };
            }
        }

        // Formats that may be copied into each other (same typeless family).
        bool CopyCompatible(DXGI_FORMAT a, DXGI_FORMAT b)
        {
            if (a == b) return true;
            auto family = [](DXGI_FORMAT f) -> int {
                switch (f)
                {
                case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 1;
                case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: return 2;
                case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return 3;
                default: return 1000 + int(f);
                }
            };
            return family(a) == family(b);
        }

        std::string StateName(D3D12_RESOURCE_STATES s)
        {
            if (s == 0) return "COMMON/PRESENT";
            static const std::pair<uint32_t, const char*> names[] = {
                { D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, "VB_CB" }, { D3D12_RESOURCE_STATE_INDEX_BUFFER, "IB" },
                { D3D12_RESOURCE_STATE_RENDER_TARGET, "RENDER_TARGET" }, { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "UAV" },
                { D3D12_RESOURCE_STATE_DEPTH_WRITE, "DEPTH_WRITE" }, { D3D12_RESOURCE_STATE_DEPTH_READ, "DEPTH_READ" },
                { D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "NON_PIXEL_SR" }, { D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "PIXEL_SR" },
                { D3D12_RESOURCE_STATE_STREAM_OUT, "SO" }, { D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, "INDIRECT" },
                { D3D12_RESOURCE_STATE_COPY_DEST, "COPY_DEST" }, { D3D12_RESOURCE_STATE_COPY_SOURCE, "COPY_SOURCE" },
                { D3D12_RESOURCE_STATE_RESOLVE_DEST, "RESOLVE_DEST" }, { D3D12_RESOURCE_STATE_RESOLVE_SOURCE, "RESOLVE_SOURCE" } };
            std::string r;
            for (auto& [bit, name] : names)
                if (uint32_t(s) & bit) { if (!r.empty()) r += "|"; r += name; }
            return r;
        }

        // ---------------------------------------------------------------- blobs
        struct Blob : Stub_ID3D10Blob
        {
            std::vector<uint8_t> data;
            void* STDMETHODCALLTYPE GetBufferPointer() override { return data.data(); }
            SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return data.size(); }
        };

        Blob* MakeBlob(const void* p, size_t n)
        {
            auto* b = new Blob();
            b->data.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
            return b;
        }

        // ---------------------------------------------------------------- resources
        struct Resource : Stub_ID3D12Resource
        {
            uint64_t id = 0;
            D3D12_RESOURCE_DESC desc{};
            D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
            uint64_t va = 0, size = 0;
            std::vector<uint8_t> memory;        // upload / readback heaps
            uint64_t lastUse = 0;               // recording session that last used it
            bool backbuffer = false;

            std::string Describe() const
            {
                char b[200];
                if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                    snprintf(b, sizeof(b), "#%llu buffer %llu bytes (%s heap)", (unsigned long long)id, (unsigned long long)desc.Width,
                             heap == D3D12_HEAP_TYPE_UPLOAD ? "upload" : heap == D3D12_HEAP_TYPE_READBACK ? "readback" : "default");
                else
                    snprintf(b, sizeof(b), "#%llu %s%ux%u x%u mips %u fmt %u flags %x", (unsigned long long)id, backbuffer ? "backbuffer " : "",
                             unsigned(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels, unsigned(desc.Format), unsigned(desc.Flags));
                return b;
            }

            void OnFinalRelease() override
            {
                Guard l(g_lock);
                if (InFlight(lastUse))
                    Error("RELEASED_WHILE_IN_USE", "resource %s released, but command list session %llu that uses it has not finished (GPU done up to %llu)%s",
                          Describe().c_str(), (unsigned long long)lastUse, (unsigned long long)g.completedSerial,
                          g.recording && g.recordingSerial == lastUse ? " - the list is still being recorded" : "");
                g.byVa.erase(va);
                g.live.erase(id);
                g.dead[id] = Describe();
                if (heap == D3D12_HEAP_TYPE_DEFAULT) g.defaultBytes -= size;
                delete this;
            }

            D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return desc; }
            D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override
            {
                if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) Error("GPU_VA_OF_TEXTURE", "GetGPUVirtualAddress on texture %s", Describe().c_str());
                return va;
            }
            HRESULT STDMETHODCALLTYPE Map(UINT sub, const D3D12_RANGE*, void** data) override
            {
                if (heap == D3D12_HEAP_TYPE_DEFAULT) { Error("MAP_DEFAULT_HEAP", "Map on %s", Describe().c_str()); return E_INVALIDARG; }
                if (sub != 0) Error("MAP_SUBRESOURCE", "Map subresource %u of %s", sub, Describe().c_str());
                if (data) *data = memory.data();
                return S_OK;
            }
            void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
            HRESULT STDMETHODCALLTYPE SetName(const WCHAR*) override { return S_OK; }

            uint32_t Mips() const { return desc.MipLevels ? desc.MipLevels : 1; }
            uint32_t Subresources() const
            {
                return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 : Mips() * (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize);
            }
            void SubSize(uint32_t sub, uint32_t& w, uint32_t& h, uint32_t& d) const
            {
                uint32_t mip = sub % Mips();
                w = std::max<uint32_t>(1, uint32_t(desc.Width) >> mip);
                h = std::max<uint32_t>(1, desc.Height >> mip);
                d = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<uint32_t>(1, desc.DepthOrArraySize >> mip) : 1;
            }
        };

        Resource* Live(uint64_t id)
        {
            auto it = g.live.find(id);
            return it == g.live.end() ? nullptr : it->second;
        }

        std::string DeadName(uint64_t id)
        {
            auto it = g.dead.find(id);
            return it == g.dead.end() ? "#" + std::to_string(id) + " (unknown)" : it->second;
        }

        Resource* ResourceAtVa(uint64_t va, uint64_t size)
        {
            auto it = g.byVa.upper_bound(va);
            if (it == g.byVa.begin()) return nullptr;
            --it;
            Resource* r = it->second;
            if (va + size > r->va + r->size) return nullptr;
            return r;
        }

        Resource* Unwrap(ID3D12Resource* r) { return static_cast<Resource*>(static_cast<Stub_ID3D12Resource*>(r)); }

        // ---------------------------------------------------------------- descriptor heaps
        enum class Kind : uint8_t { Empty, Srv, NullSrv, Rtv, Dsv, Sampler };
        constexpr uint32_t kIncrement = 32;

        struct Slot
        {
            Kind kind = Kind::Empty;
            uint64_t resource = 0;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            uint32_t dimension = 0;
            uint64_t lastUse = 0;       // shader-visible heaps: session that may read it
        };

        struct DescHeap : Stub_ID3D12DescriptorHeap
        {
            uint32_t index = 0;
            D3D12_DESCRIPTOR_HEAP_DESC desc{};
            std::vector<Slot> slots;
            uint64_t lastUse = 0;
            uint64_t Base() const { return uint64_t(index + 1) << 40; }
            bool Visible() const { return desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE; }

            void OnFinalRelease() override
            {
                Guard l(g_lock);
                if (InFlight(lastUse)) Error("HEAP_RELEASED_WHILE_IN_USE", "descriptor heap %u released while in use", index);
                g.heaps[index] = nullptr;
                delete this;
            }
            D3D12_DESCRIPTOR_HEAP_DESC STDMETHODCALLTYPE GetDesc() override { return desc; }
            D3D12_CPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE GetCPUDescriptorHandleForHeapStart() override { return { SIZE_T(Base()) }; }
            D3D12_GPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE GetGPUDescriptorHandleForHeapStart() override
            {
                if (!Visible()) Error("GPU_HANDLE_OF_CPU_HEAP", "GetGPUDescriptorHandleForHeapStart on a non shader-visible heap");
                return { Base() };
            }
        };

        const char* HeapTypeName(D3D12_DESCRIPTOR_HEAP_TYPE t)
        {
            switch (t)
            {
            case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: return "CBV_SRV_UAV";
            case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: return "SAMPLER";
            case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: return "RTV";
            case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: return "DSV";
            default: return "?";
            }
        }

        // Resolves a descriptor handle; reports and returns null when it is not a valid slot.
        Slot* FindSlot(uint64_t ptr, D3D12_DESCRIPTOR_HEAP_TYPE type, const char* what, DescHeap** heapOut = nullptr)
        {
            uint64_t hi = ptr >> 40;
            DescHeap* h = (hi >= 1 && hi <= g.heaps.size()) ? g.heaps[hi - 1] : nullptr;
            if (!h)
            {
                Error("BAD_DESCRIPTOR_HANDLE", "%s: handle %llx is not in a live descriptor heap", what, (unsigned long long)ptr);
                return nullptr;
            }
            uint64_t off = ptr & ((1ull << 40) - 1);
            if (off % kIncrement || off / kIncrement >= h->slots.size())
            {
                Error("BAD_DESCRIPTOR_HANDLE", "%s: handle offset %llu outside heap %u (%u descriptors)", what, (unsigned long long)(off / kIncrement), h->index,
                      unsigned(h->slots.size()));
                return nullptr;
            }
            if (h->desc.Type != type)
            {
                Error("WRONG_HEAP_TYPE", "%s: handle in a %s heap, expected %s", what, HeapTypeName(h->desc.Type), HeapTypeName(type));
                return nullptr;
            }
            if (heapOut) *heapOut = h;
            return &h->slots[off / kIncrement];
        }

        // ---------------------------------------------------------------- root signatures / PSOs
        struct RootSignature : Stub_ID3D12RootSignature
        {
            struct Param { D3D12_ROOT_PARAMETER_TYPE type; std::vector<D3D12_DESCRIPTOR_RANGE> ranges; uint32_t constants = 0; };
            std::vector<Param> params;
        };

        struct SerializedRoot { std::vector<RootSignature::Param> params; };
        std::vector<std::unique_ptr<SerializedRoot>> g_serialized;

        struct PipelineState : Stub_ID3D12PipelineState
        {
            RootSignature* root = nullptr;
            UINT numRtv = 0;
            DXGI_FORMAT rtv[8]{};
            DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
            D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType{};
            bool gs = false;
        };

        RootSignature* UnwrapRoot(ID3D12RootSignature* r) { return r ? static_cast<RootSignature*>(static_cast<Stub_ID3D12RootSignature*>(r)) : nullptr; }
        PipelineState* UnwrapPso(ID3D12PipelineState* p) { return p ? static_cast<PipelineState*>(static_cast<Stub_ID3D12PipelineState*>(p)) : nullptr; }

        // ---------------------------------------------------------------- allocators / lists
        struct CommandAllocator : Stub_ID3D12CommandAllocator
        {
            uint64_t lastUse = 0;
            CommandList* open = nullptr;
            HRESULT STDMETHODCALLTYPE Reset() override;
        };

        struct CommandList : Stub_ID3D12GraphicsCommandList
        {
            bool isOpen = false, failed = false;
            uint64_t serial = 0;
            CommandAllocator* allocator = nullptr;
            DescHeap* viewHeap = nullptr;
            DescHeap* samplerHeap = nullptr;
            RootSignature* root = nullptr;
            PipelineState* pso = nullptr;
            uint64_t rootCbv[16]{};
            uint64_t rootTable[16]{};
            Slot rtv[8]{};
            uint32_t rtvCount = 0;
            Slot dsv{};
            bool dsvBound = false;
            bool viewport = false, scissor = false, topology = false;
            D3D12_INDEX_BUFFER_VIEW ib{};
            uint32_t draws = 0, copies = 0;
            std::string firstFailure;

            void Fail(const char* what)
            {
                if (!failed) firstFailure = what;
                failed = true;
            }

            bool Use(Resource* r, const char* what)
            {
                if (!r) return false;
                r->lastUse = serial;
                (void)what;
                return true;
            }

            bool Recording(const char* what)
            {
                if (isOpen) return true;
                Error("LIST_NOT_OPEN", "%s on a closed command list", what);
                return false;
            }

            void Context(const char* what)
            {
                char b[160];
                snprintf(b, sizeof(b), "list session %llu, %s after %u draws / %u copies", (unsigned long long)serial, what, draws, copies);
                g.context = b;
            }

            // -------- D3D12 API
            HRESULT STDMETHODCALLTYPE SetName(const WCHAR*) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE Close() override
            {
                Guard l(g_lock);
                if (!isOpen) { Error("CLOSE_TWICE", "Close on a list that is not recording"); return E_FAIL; }
                isOpen = false;
                if (allocator) allocator->open = nullptr;
                if (g.recording == this) g.recording = nullptr;
                if (failed)
                {
                    Error("CLOSE_FAILED", "Close returns E_INVALIDARG: the list recorded an invalid call (%s)", firstFailure.c_str());
                    return E_INVALIDARG;
                }
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE Reset(ID3D12CommandAllocator* a, ID3D12PipelineState* initial) override
            {
                Guard l(g_lock);
                if (isOpen) { Error("RESET_OPEN_LIST", "Reset on a list that is still recording"); return E_FAIL; }
                auto* alloc = static_cast<CommandAllocator*>(static_cast<Stub_ID3D12CommandAllocator*>(a));
                if (alloc->open) Error("ALLOCATOR_SHARED", "allocator already used by a recording list");
                allocator = alloc;
                alloc->open = this;
                serial = g.nextSerial++;
                alloc->lastUse = serial;
                isOpen = true;
                failed = false;
                firstFailure.clear();
                viewHeap = samplerHeap = nullptr;
                root = nullptr;
                pso = UnwrapPso(initial);
                memset(rootCbv, 0, sizeof(rootCbv));
                memset(rootTable, 0, sizeof(rootTable));
                rtvCount = 0;
                dsvBound = false;
                viewport = scissor = topology = false;
                ib = {};
                draws = copies = 0;
                if (g.recording && g.recording != this) Error("TWO_LISTS_RECORDING", "another list is still recording");
                g.recording = this;
                g.recordingSerial = serial;
                return S_OK;
            }

            void STDMETHODCALLTYPE ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER* b) override
            {
                Guard l(g_lock);
                if (!Recording("ResourceBarrier")) return;
                for (UINT i = 0; i < n; i++)
                {
                    if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
                    const auto& t = b[i].Transition;
                    Resource* r = Unwrap(t.pResource);
                    if (!r || !Live(r->id)) { Error("BARRIER_DEAD_RESOURCE", "barrier on a released resource"); Fail("barrier on released resource"); continue; }
                    Use(r, "barrier");
                    if (r->heap != D3D12_HEAP_TYPE_DEFAULT)
                    {
                        Error("BARRIER_ON_CPU_HEAP", "barrier on %s", r->Describe().c_str());
                        Fail("barrier on upload/readback resource");
                    }
                    if (t.StateBefore == t.StateAfter)
                    {
                        Error("BARRIER_SAME_STATE", "barrier %s -> same state on %s", StateName(t.StateBefore).c_str(), r->Describe().c_str());
                        Fail("barrier with StateBefore == StateAfter");
                    }
                    if (t.StateBefore != r->state)
                        Error("BARRIER_STATE_MISMATCH", "barrier says %s -> %s, but %s is in %s", StateName(t.StateBefore).c_str(),
                              StateName(t.StateAfter).c_str(), r->Describe().c_str(), StateName(r->state).c_str());
                    if ((t.StateAfter & D3D12_RESOURCE_STATE_RENDER_TARGET) && !(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
                    {
                        Error("BARRIER_RT_WITHOUT_FLAG", "transition to RENDER_TARGET of %s (no ALLOW_RENDER_TARGET)", r->Describe().c_str());
                        Fail("RENDER_TARGET state without ALLOW_RENDER_TARGET");
                    }
                    if ((t.StateAfter & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)) && !(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
                    {
                        Error("BARRIER_DEPTH_WITHOUT_FLAG", "transition to DEPTH of %s (no ALLOW_DEPTH_STENCIL)", r->Describe().c_str());
                        Fail("DEPTH state without ALLOW_DEPTH_STENCIL");
                    }
                    uint32_t writeBits = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_STREAM_OUT;
                    uint32_t after = uint32_t(t.StateAfter);
                    if ((after & writeBits) && (after & ~writeBits || __builtin_popcount(after & writeBits) > 1))
                    {
                        Error("BARRIER_INVALID_STATE_COMBINATION", "state %s combines a write state", StateName(t.StateAfter).c_str());
                        Fail("invalid state combination");
                    }
                    r->state = t.StateAfter;
                }
            }

            // ---- descriptors / root
            void STDMETHODCALLTYPE SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap* const* heaps) override
            {
                Guard l(g_lock);
                if (!Recording("SetDescriptorHeaps")) return;
                viewHeap = samplerHeap = nullptr;
                for (UINT i = 0; i < n; i++)
                {
                    auto* h = static_cast<DescHeap*>(static_cast<Stub_ID3D12DescriptorHeap*>(heaps[i]));
                    if (!h->Visible()) { Error("SET_CPU_HEAP", "SetDescriptorHeaps with a non shader-visible heap"); Fail("non-visible heap bound"); }
                    if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) viewHeap = h;
                    else if (h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) samplerHeap = h;
                    h->lastUse = serial;
                }
            }
            void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12RootSignature* r) override
            {
                Guard l(g_lock);
                if (!Recording("SetGraphicsRootSignature")) return;
                RootSignature* nr = UnwrapRoot(r);
                if (nr != root) { memset(rootCbv, 0, sizeof(rootCbv)); memset(rootTable, 0, sizeof(rootTable)); }
                root = nr;
            }
            void STDMETHODCALLTYPE SetPipelineState(ID3D12PipelineState* p) override
            {
                Guard l(g_lock);
                if (!Recording("SetPipelineState")) return;
                if (!p) { Error("NULL_PSO", "SetPipelineState(null)"); Fail("null PSO"); }
                pso = UnwrapPso(p);
            }
            void STDMETHODCALLTYPE SetGraphicsRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override
            {
                Guard l(g_lock);
                if (!Recording("SetGraphicsRootConstantBufferView")) return;
                if (!root || i >= root->params.size() || root->params[i].type != D3D12_ROOT_PARAMETER_TYPE_CBV)
                { Error("ROOT_PARAM_MISMATCH", "root CBV at parameter %u does not match the root signature", i); Fail("root CBV mismatch"); return; }
                if (a % 256) Error("CBV_ALIGNMENT", "root CBV address %llx not 256-byte aligned", (unsigned long long)a);
                rootCbv[i] = a;
            }
            void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) override
            {
                Guard l(g_lock);
                if (!Recording("SetGraphicsRootDescriptorTable")) return;
                if (!root || i >= root->params.size() || root->params[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                { Error("ROOT_PARAM_MISMATCH", "descriptor table at parameter %u does not match the root signature", i); Fail("root table mismatch"); return; }
                rootTable[i] = h.ptr;
            }
            void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(UINT i, UINT n, const void*, UINT off) override
            {
                Guard l(g_lock);
                if (!Recording("SetGraphicsRoot32BitConstants")) return;
                if (!root || i >= root->params.size() || root->params[i].type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ||
                    off + n > root->params[i].constants)
                { Error("ROOT_PARAM_MISMATCH", "root constants at parameter %u (%u+%u) do not match the root signature", i, off, n); Fail("root constants mismatch"); }
                rootCbv[i] = 1;
            }

            // ---- output merger / rasterizer / input assembler
            void STDMETHODCALLTYPE OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) override
            {
                Guard l(g_lock);
                if (!Recording("OMSetRenderTargets")) return;
                rtvCount = 0;
                dsvBound = false;
                for (UINT i = 0; i < n; i++)
                {
                    uint64_t ptr = single ? rtvs[0].ptr + uint64_t(i) * kIncrement : rtvs[i].ptr;
                    Slot* s = FindSlot(ptr, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, "OMSetRenderTargets RTV");
                    if (!s) { Fail("bad RTV handle"); continue; }
                    if (s->kind != Kind::Rtv) { Error("RTV_NOT_WRITTEN", "RTV slot %u was never written", i); Fail("uninitialised RTV"); continue; }
                    if (!Live(s->resource)) { Error("RTV_DEAD_RESOURCE", "RTV %u refers to released %s", i, DeadName(s->resource).c_str()); Fail("RTV of released resource"); }
                    rtv[rtvCount++] = *s;
                }
                if (ds)
                {
                    Slot* s = FindSlot(ds->ptr, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, "OMSetRenderTargets DSV");
                    if (!s) Fail("bad DSV handle");
                    else if (s->kind != Kind::Dsv) { Error("DSV_NOT_WRITTEN", "DSV slot was never written"); Fail("uninitialised DSV"); }
                    else
                    {
                        if (!Live(s->resource)) { Error("DSV_DEAD_RESOURCE", "DSV refers to released %s", DeadName(s->resource).c_str()); Fail("DSV of released resource"); }
                        dsv = *s;
                        dsvBound = true;
                    }
                }
            }
            void STDMETHODCALLTYPE RSSetViewports(UINT n, const D3D12_VIEWPORT* v) override
            {
                Guard l(g_lock);
                for (UINT i = 0; i < n; i++)
                    if (!(v[i].Width > 0 && v[i].Height > 0) || v[i].MinDepth < 0 || v[i].MaxDepth > 1 || v[i].MinDepth > v[i].MaxDepth ||
                        v[i].Width > 32768 || v[i].Height > 32768)
                        Error("BAD_VIEWPORT", "viewport %g,%g %gx%g depth %g..%g", v[i].TopLeftX, v[i].TopLeftY, v[i].Width, v[i].Height, v[i].MinDepth, v[i].MaxDepth);
                viewport = n > 0;
            }
            void STDMETHODCALLTYPE RSSetScissorRects(UINT n, const D3D12_RECT* r) override
            {
                Guard l(g_lock);
                for (UINT i = 0; i < n; i++)
                    if (r[i].right < r[i].left || r[i].bottom < r[i].top)
                        Error("BAD_SCISSOR", "scissor %d,%d - %d,%d", r[i].left, r[i].top, r[i].right, r[i].bottom);
                scissor = n > 0;
            }
            void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY) override { topology = true; }
            void STDMETHODCALLTYPE OMSetBlendFactor(const FLOAT*) override {}
            void STDMETHODCALLTYPE OMSetStencilRef(UINT) override {}
            void STDMETHODCALLTYPE IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* v) override
            {
                Guard l(g_lock);
                ib = v ? *v : D3D12_INDEX_BUFFER_VIEW{};
                if (v && !ResourceAtVa(v->BufferLocation, v->SizeInBytes))
                { Error("IB_OUT_OF_RANGE", "index buffer %llx + %u not inside a live buffer", (unsigned long long)v->BufferLocation, v->SizeInBytes); Fail("bad IB"); }
            }

            // ---- draws
            void ValidateDraw(bool indexed, UINT count)
            {
                draws++;
                Context("draw");
                if (!pso) { Error("DRAW_NO_PSO", "draw without pipeline state"); Fail("draw without PSO"); return; }
                if (!root) { Error("DRAW_NO_ROOT", "draw without root signature"); Fail("draw without root signature"); return; }
                if (pso->root && pso->root != root) { Error("PSO_ROOT_MISMATCH", "PSO was created with another root signature"); Fail("PSO/root mismatch"); }
                if (!viewport || !scissor) Error("DRAW_NO_VIEWPORT", "draw without viewport/scissor");
                if (!topology) Error("DRAW_NO_TOPOLOGY", "draw without primitive topology");

                std::vector<uint64_t> readResources;
                for (size_t i = 0; i < root->params.size(); i++)
                {
                    const auto& p = root->params[i];
                    if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                    {
                        Resource* r = rootCbv[i] ? ResourceAtVa(rootCbv[i], 16) : nullptr;
                        if (!r) { Error("CBV_UNBOUND", "root CBV %zu unbound or outside a live buffer (%llx)", i, (unsigned long long)rootCbv[i]); Fail("bad root CBV"); }
                        else Use(r, "cbv");
                    }
                    else if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
                    {
                        if (!rootCbv[i]) Error("CONSTANTS_UNBOUND", "root constants %zu never set", i);
                    }
                    else if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                    {
                        if (!rootTable[i]) { Error("TABLE_UNBOUND", "descriptor table %zu unbound", i); Fail("unbound table"); continue; }
                        for (const auto& range : p.ranges)
                        {
                            bool sampler = range.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                            DescHeap* bound = sampler ? samplerHeap : viewHeap;
                            uint64_t start = rootTable[i] + uint64_t(range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? 0 : range.OffsetInDescriptorsFromTableStart) * kIncrement;
                            DescHeap* h = nullptr;
                            Slot* first = FindSlot(start, sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, "descriptor table", &h);
                            if (!first) { Fail("bad table handle"); continue; }
                            if (h != bound) { Error("TABLE_NOT_IN_BOUND_HEAP", "table %zu points into heap %u, which is not bound with SetDescriptorHeaps", i, h->index); Fail("table outside bound heap"); }
                            size_t firstIndex = size_t(first - h->slots.data());
                            if (firstIndex + range.NumDescriptors > h->slots.size())
                            { Error("TABLE_PAST_HEAP_END", "table %zu: %u descriptors from %zu run past the heap end (%zu)", i, range.NumDescriptors, firstIndex, h->slots.size()); Fail("table past heap end"); continue; }
                            for (UINT k = 0; k < range.NumDescriptors; k++)
                            {
                                Slot& s = h->slots[firstIndex + k];
                                s.lastUse = serial;
                                if (s.kind == Kind::Empty) { Error("DESCRIPTOR_NOT_WRITTEN", "table %zu descriptor %u never written", i, k); continue; }
                                if (sampler) continue;
                                if (s.kind != Kind::Srv) continue;
                                Resource* r = Live(s.resource);
                                if (!r) { Error("SRV_DEAD_RESOURCE", "table %zu descriptor %u: SRV of released %s", i, k, DeadName(s.resource).c_str()); Fail("SRV of released resource"); continue; }
                                Use(r, "srv");
                                bool buffer = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
                                uint32_t readBits = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                                if (!(r->state & readBits) && !(buffer && r->state == D3D12_RESOURCE_STATE_COMMON))
                                    Error("SRV_WRONG_STATE", "table %zu descriptor %u: %s is in %s while a shader reads it", i, k, r->Describe().c_str(), StateName(r->state).c_str());
                                readResources.push_back(r->id);
                            }
                        }
                    }
                }

                if (rtvCount != pso->numRtv)
                    Error("PSO_RTV_COUNT", "%u render targets bound, PSO expects %u", rtvCount, pso->numRtv);
                for (uint32_t i = 0; i < rtvCount; i++)
                {
                    Resource* r = Live(rtv[i].resource);
                    if (!r) { Error("DRAW_DEAD_RTV", "render target %u released", i); Fail("draw into released RT"); continue; }
                    Use(r, "rtv");
                    if (r->state != D3D12_RESOURCE_STATE_RENDER_TARGET)
                        Error("RTV_WRONG_STATE", "render target %u %s is in %s", i, r->Describe().c_str(), StateName(r->state).c_str());
                    if (i < pso->numRtv && pso->rtv[i] != rtv[i].format)
                        Error("PSO_RTV_FORMAT", "render target %u format %u, PSO has %u", i, unsigned(rtv[i].format), unsigned(pso->rtv[i]));
                    if (std::find(readResources.begin(), readResources.end(), r->id) != readResources.end())
                        Error("READ_WRITE_HAZARD", "render target %u %s is also read through an SRV", i, r->Describe().c_str());
                }
                if (dsvBound)
                {
                    Resource* r = Live(dsv.resource);
                    if (!r) { Error("DRAW_DEAD_DSV", "depth target released"); Fail("draw into released depth"); }
                    else
                    {
                        Use(r, "dsv");
                        if (!(r->state & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)))
                            Error("DSV_WRONG_STATE", "depth target %s is in %s", r->Describe().c_str(), StateName(r->state).c_str());
                        if (std::find(readResources.begin(), readResources.end(), r->id) != readResources.end())
                            Error("READ_WRITE_HAZARD", "depth target %s is also read through an SRV", r->Describe().c_str());
                    }
                    if (pso->dsv != dsv.format) Error("PSO_DSV_FORMAT", "depth format %u bound, PSO has %u", unsigned(dsv.format), unsigned(pso->dsv));
                }
                else if (pso->dsv != DXGI_FORMAT_UNKNOWN)
                    Error("PSO_DSV_FORMAT", "no depth target bound, PSO has depth format %u", unsigned(pso->dsv));

                if (indexed)
                {
                    Resource* r = ib.BufferLocation ? ResourceAtVa(ib.BufferLocation, ib.SizeInBytes) : nullptr;
                    if (!r) { Error("DRAW_NO_IB", "indexed draw without a valid index buffer"); Fail("no IB"); }
                    else
                    {
                        Use(r, "ib");
                        uint32_t stride = ib.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
                        if (uint64_t(count) * stride > ib.SizeInBytes)
                            Error("IB_TOO_SMALL", "%u indices, index buffer holds %u", count, ib.SizeInBytes / stride);
                    }
                }
            }
            void STDMETHODCALLTYPE DrawInstanced(UINT v, UINT, UINT, UINT) override
            {
                Guard l(g_lock);
                if (!Recording("DrawInstanced")) return;
                ValidateDraw(false, v);
            }
            void STDMETHODCALLTYPE DrawIndexedInstanced(UINT n, UINT, UINT, INT, UINT) override
            {
                Guard l(g_lock);
                if (!Recording("DrawIndexedInstanced")) return;
                ValidateDraw(true, n);
            }

            // ---- clears
            void STDMETHODCALLTYPE ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT*, UINT, const D3D12_RECT*) override
            {
                Guard l(g_lock);
                if (!Recording("ClearRenderTargetView")) return;
                Context("ClearRenderTargetView");
                Slot* s = FindSlot(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, "ClearRenderTargetView");
                if (!s || s->kind != Kind::Rtv) { Error("CLEAR_BAD_RTV", "clear of an invalid RTV"); Fail("clear bad RTV"); return; }
                Resource* r = Live(s->resource);
                if (!r) { Error("CLEAR_DEAD_RTV", "clear of released %s", DeadName(s->resource).c_str()); Fail("clear of released RT"); return; }
                Use(r, "clear");
                if (r->state != D3D12_RESOURCE_STATE_RENDER_TARGET)
                    Error("CLEAR_WRONG_STATE", "ClearRenderTargetView on %s in %s", r->Describe().c_str(), StateName(r->state).c_str());
            }
            void STDMETHODCALLTYPE ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS, FLOAT depth, UINT8, UINT, const D3D12_RECT*) override
            {
                Guard l(g_lock);
                if (!Recording("ClearDepthStencilView")) return;
                Context("ClearDepthStencilView");
                Slot* s = FindSlot(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, "ClearDepthStencilView");
                if (!s || s->kind != Kind::Dsv) { Error("CLEAR_BAD_DSV", "clear of an invalid DSV"); Fail("clear bad DSV"); return; }
                if (!(depth >= 0.0f && depth <= 1.0f)) { Error("CLEAR_DEPTH_RANGE", "depth clear value %g outside 0..1", depth); Fail("depth clear out of range"); }
                Resource* r = Live(s->resource);
                if (!r) { Error("CLEAR_DEAD_DSV", "clear of released %s", DeadName(s->resource).c_str()); Fail("clear of released depth"); return; }
                Use(r, "clear");
                if (r->state != D3D12_RESOURCE_STATE_DEPTH_WRITE)
                    Error("CLEAR_WRONG_STATE", "ClearDepthStencilView on %s in %s", r->Describe().c_str(), StateName(r->state).c_str());
            }

            // ---- copies
            bool CheckFootprint(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, Resource* buf, const char* what)
            {
                const auto& f = fp.Footprint;
                FormatInfo fi = Info(f.Format);
                if (fp.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)
                { Error("FOOTPRINT_ALIGNMENT", "%s: footprint offset %llu not 512-byte aligned", what, (unsigned long long)fp.Offset); return false; }
                if (f.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
                { Error("FOOTPRINT_PITCH", "%s: row pitch %u not 256-byte aligned", what, f.RowPitch); return false; }
                uint32_t blocksW = (f.Width + fi.block - 1) / fi.block, blocksH = (f.Height + fi.block - 1) / fi.block;
                if (fi.block > 1 && (f.Width % 4 || f.Height % 4))
                { Error("FOOTPRINT_BC_SIZE", "%s: block-compressed footprint %ux%u not a multiple of 4", what, f.Width, f.Height); return false; }
                if (uint64_t(blocksW) * fi.bytes > f.RowPitch)
                { Error("FOOTPRINT_PITCH", "%s: row pitch %u smaller than a row (%u bytes)", what, f.RowPitch, blocksW * fi.bytes); return false; }
                uint64_t end = fp.Offset + uint64_t(f.RowPitch) * (uint64_t(blocksH) * f.Depth - 1) + uint64_t(blocksW) * fi.bytes;
                if (end > buf->desc.Width)
                { Error("FOOTPRINT_PAST_BUFFER", "%s: footprint ends at %llu, buffer has %llu bytes", what, (unsigned long long)end, (unsigned long long)buf->desc.Width); return false; }
                return true;
            }

            void STDMETHODCALLTYPE CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT dx, UINT dy, UINT dz,
                                                     const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) override
            {
                Guard l(g_lock);
                if (!Recording("CopyTextureRegion")) return;
                copies++;
                Context("CopyTextureRegion");
                Resource* d = Unwrap(dst->pResource);
                Resource* s = Unwrap(src->pResource);
                if (!Live(d->id) || !Live(s->id)) { Error("COPY_DEAD_RESOURCE", "copy with a released resource"); Fail("copy with released resource"); return; }
                Use(d, "copy dst");
                Use(s, "copy src");

                // source extent
                uint32_t sw, sh, sd;
                DXGI_FORMAT sfmt;
                if (src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                {
                    if (s->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || src->SubresourceIndex >= s->Subresources())
                    { Error("COPY_BAD_SUBRESOURCE", "source subresource %u of %s", src->SubresourceIndex, s->Describe().c_str()); Fail("bad source subresource"); return; }
                    s->SubSize(src->SubresourceIndex, sw, sh, sd);
                    sfmt = s->desc.Format;
                    if (s->state != D3D12_RESOURCE_STATE_COPY_SOURCE)
                        Error("COPY_SRC_STATE", "copy source %s is in %s", s->Describe().c_str(), StateName(s->state).c_str());
                }
                else
                {
                    if (s->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
                    { Error("COPY_FOOTPRINT_NOT_BUFFER", "placed footprint on texture %s", s->Describe().c_str()); Fail("footprint on texture"); return; }
                    if (!CheckFootprint(src->PlacedFootprint, s, "copy source")) { Fail("bad source footprint"); return; }
                    sw = src->PlacedFootprint.Footprint.Width;
                    sh = src->PlacedFootprint.Footprint.Height;
                    sd = src->PlacedFootprint.Footprint.Depth;
                    sfmt = src->PlacedFootprint.Footprint.Format;
                }

                // destination extent
                uint32_t dw, dh, ddp;
                DXGI_FORMAT dfmt;
                if (dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                {
                    if (d->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || dst->SubresourceIndex >= d->Subresources())
                    { Error("COPY_BAD_SUBRESOURCE", "destination subresource %u of %s", dst->SubresourceIndex, d->Describe().c_str()); Fail("bad dest subresource"); return; }
                    d->SubSize(dst->SubresourceIndex, dw, dh, ddp);
                    dfmt = d->desc.Format;
                    if (d->state != D3D12_RESOURCE_STATE_COPY_DEST)
                        Error("COPY_DST_STATE", "copy destination %s is in %s", d->Describe().c_str(), StateName(d->state).c_str());
                }
                else
                {
                    if (d->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
                    { Error("COPY_FOOTPRINT_NOT_BUFFER", "placed footprint on texture %s", d->Describe().c_str()); Fail("footprint on texture"); return; }
                    if (!CheckFootprint(dst->PlacedFootprint, d, "copy destination")) { Fail("bad dest footprint"); return; }
                    dw = dst->PlacedFootprint.Footprint.Width;
                    dh = dst->PlacedFootprint.Footprint.Height;
                    ddp = dst->PlacedFootprint.Footprint.Depth;
                    dfmt = dst->PlacedFootprint.Footprint.Format;
                    if (d->heap == D3D12_HEAP_TYPE_DEFAULT && d->state != D3D12_RESOURCE_STATE_COPY_DEST && d->state != D3D12_RESOURCE_STATE_COMMON)
                        Error("COPY_DST_STATE", "copy destination %s is in %s", d->Describe().c_str(), StateName(d->state).c_str());
                }
                if (!CopyCompatible(sfmt, dfmt))
                { Error("COPY_FORMAT", "copy between formats %u and %u", unsigned(sfmt), unsigned(dfmt)); Fail("copy format mismatch"); }

                FormatInfo fi = Info(sfmt);
                uint32_t al = fi.block;
                auto alignUp = [al](uint32_t v) { return (v + al - 1) / al * al; };
                uint32_t sl = 0, st = 0, sf = 0, sr = sw, sb = sh, sbk = sd;
                if (box) { sl = box->left; st = box->top; sf = box->front; sr = box->right; sb = box->bottom; sbk = box->back; }
                if (sr <= sl || sb <= st || sbk <= sf)
                { Error("COPY_EMPTY_BOX", "empty copy box %u,%u - %u,%u", sl, st, sr, sb); Fail("empty box"); return; }
                if (sr > alignUp(sw) || sb > alignUp(sh) || sbk > sd)
                {
                    Error("COPY_BOX_OUTSIDE_SOURCE", "box %u,%u - %u,%u outside source %ux%u (%s)", sl, st, sr, sb, sw, sh, s->Describe().c_str());
                    Fail("copy box outside source");
                    return;
                }
                if (al > 1 && (sl % al || st % al || (sr % al && sr != sw) || (sb % al && sb != sh)))
                { Error("COPY_BOX_ALIGNMENT", "block-compressed box %u,%u - %u,%u not block aligned (source %ux%u)", sl, st, sr, sb, sw, sh); Fail("BC box alignment"); }
                uint32_t cw = sr - sl, ch = sb - st, cd = sbk - sf;
                // With an explicit box the region must stay inside the destination subresource; block
                // formats may round up to the block size only where the subresource is at least one
                // block wide/high (a 4x4 box into a 2x2 BC mip is rejected by D3D12). Without a box the
                // whole footprint is copied, which D3D12 allows for small BC mips.
                auto limit = [&](uint32_t v) { return box && v < al ? v : alignUp(v); };
                if (dx + cw > limit(dw) || dy + ch > limit(dh) || dz + cd > ddp)
                {
                    Error("COPY_OUTSIDE_DEST", "copy of %ux%u to %u,%u exceeds destination %ux%u (%s)", cw, ch, dx, dy, dw, dh, d->Describe().c_str());
                    Fail("copy outside destination");
                }
            }

            void STDMETHODCALLTYPE CopyBufferRegion(ID3D12Resource* dst, UINT64 doff, ID3D12Resource* src, UINT64 soff, UINT64 n) override
            {
                Guard l(g_lock);
                if (!Recording("CopyBufferRegion")) return;
                copies++;
                Context("CopyBufferRegion");
                Resource* d = Unwrap(dst);
                Resource* s = Unwrap(src);
                if (!Live(d->id) || !Live(s->id)) { Error("COPY_DEAD_RESOURCE", "buffer copy with a released resource"); Fail("copy with released resource"); return; }
                Use(d, "copy dst");
                Use(s, "copy src");
                if (doff + n > d->desc.Width || soff + n > s->desc.Width)
                {
                    Error("BUFFER_COPY_RANGE", "copy %llu bytes %llu -> %llu outside buffers (%llu / %llu)", (unsigned long long)n, (unsigned long long)soff,
                          (unsigned long long)doff, (unsigned long long)s->desc.Width, (unsigned long long)d->desc.Width);
                    Fail("buffer copy out of range");
                }
                if (d->heap == D3D12_HEAP_TYPE_DEFAULT && d->state != D3D12_RESOURCE_STATE_COPY_DEST && d->state != D3D12_RESOURCE_STATE_COMMON)
                    Error("COPY_DST_STATE", "buffer copy destination %s is in %s", d->Describe().c_str(), StateName(d->state).c_str());
            }
        };

        HRESULT STDMETHODCALLTYPE CommandAllocator::Reset()
        {
            Guard l(g_lock);
            if (open) { Error("ALLOCATOR_RESET_WHILE_RECORDING", "allocator reset while a list records into it"); return E_FAIL; }
            if (InFlight(lastUse))
            {
                Error("ALLOCATOR_RESET_IN_USE", "allocator reset while session %llu is still executing (GPU done up to %llu)",
                      (unsigned long long)lastUse, (unsigned long long)g.completedSerial);
                Remove("command allocator reset while its commands were executing");
            }
            return S_OK;
        }

        // ---------------------------------------------------------------- fences / queue / events
        struct Event { bool signaled = false; };

        struct Fence : Stub_ID3D12Fence
        {
            uint64_t completed = 0;
            UINT64 STDMETHODCALLTYPE GetCompletedValue() override { Guard l(g_lock); return completed; }
            HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 value, HANDLE event) override;
            HRESULT STDMETHODCALLTYPE Signal(UINT64 value) override { Guard l(g_lock); completed = value; return S_OK; }
        };

        struct PendingSignal { uint64_t serial; Fence* fence; uint64_t value; };
        std::vector<PendingSignal> g_signals;

        // The "GPU" finishes everything submitted before fence reaches value.
        void CompleteUpTo(Fence* f, uint64_t value)
        {
            for (auto it = g_signals.begin(); it != g_signals.end();)
            {
                if (it->fence == f && it->value <= value)
                {
                    g.completedSerial = std::max(g.completedSerial, it->serial);
                    g.submitted.erase(g.submitted.begin(), g.submitted.upper_bound(g.completedSerial));
                    f->completed = std::max(f->completed, it->value);
                    it = g_signals.erase(it);
                }
                else ++it;
            }
        }

        HRESULT STDMETHODCALLTYPE Fence::SetEventOnCompletion(UINT64 value, HANDLE event)
        {
            Guard l(g_lock);
            bool pending = false;
            for (auto& s : g_signals) if (s.fence == this && s.value >= value) pending = true;
            if (!pending && completed < value)
                Error("WAIT_NEVER_SIGNALED", "waiting for fence value %llu that was never signaled (completed %llu)", (unsigned long long)value, (unsigned long long)completed);
            CompleteUpTo(this, value);
            if (event) static_cast<Event*>(event)->signaled = true;
            return S_OK;
        }

        struct CommandQueue : Stub_ID3D12CommandQueue
        {
            void STDMETHODCALLTYPE ExecuteCommandLists(UINT n, ID3D12CommandList* const* lists) override
            {
                Guard l(g_lock);
                for (UINT i = 0; i < n; i++)
                {
                    auto* cl = static_cast<CommandList*>(static_cast<Stub_ID3D12GraphicsCommandList*>(static_cast<ID3D12GraphicsCommandList*>(lists[i])));
                    if (cl->isOpen) { Error("EXECUTE_OPEN_LIST", "ExecuteCommandLists with a list that was not closed"); Remove("executing an open command list"); }
                    if (cl->failed)
                    {
                        Error("EXECUTE_FAILED_LIST", "ExecuteCommandLists with a list whose Close failed (%s)", cl->firstFailure.c_str());
                        Remove(cl->firstFailure.c_str());
                    }
                    g.lastSubmittedSerial = std::max(g.lastSubmittedSerial, cl->serial);
                    g.submitted.insert(cl->serial);
                }
            }
            HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* f, UINT64 value) override
            {
                Guard l(g_lock);
                g_signals.push_back({ g.lastSubmittedSerial, static_cast<Fence*>(static_cast<Stub_ID3D12Fence*>(f)), value });
                return S_OK;
            }
            D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override { return { D3D12_COMMAND_LIST_TYPE_DIRECT }; }
        };

        // ---------------------------------------------------------------- swap chain / factory
        Resource* NewResource(const D3D12_RESOURCE_DESC& d, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state);

        struct SwapChain : Stub_IDXGISwapChain3
        {
            Resource* buffers[2]{};
            UINT current = 0;
            UINT width = 1280, height = 720;

            void CreateBuffers()
            {
                for (auto& b : buffers)
                {
                    D3D12_RESOURCE_DESC d{};
                    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    d.Width = width;
                    d.Height = height;
                    d.DepthOrArraySize = 1;
                    d.MipLevels = 1;
                    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    d.SampleDesc.Count = 1;
                    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                    b = NewResource(d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_PRESENT);
                    b->backbuffer = true;
                }
            }
            HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID riid, void** out) override
            {
                Guard l(g_lock);
                if (i >= 2 || !buffers[i]) return DXGI_ERROR_INVALID_CALL;
                return buffers[i]->QueryInterface(riid, out);
            }
            UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return current; }
            HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override
            {
                Guard l(g_lock);
                g.presents++;
                Resource* b = buffers[current];
                if (b && b->state != D3D12_RESOURCE_STATE_PRESENT)
                    Error("PRESENT_STATE", "back buffer %u presented in state %s", current, StateName(b->state).c_str());
                current ^= 1;
                if (g.presents % 1800 == 0) Summary();
                if (g.removedReason != S_OK) return DXGI_ERROR_DEVICE_REMOVED;
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT w, UINT h, DXGI_FORMAT, UINT) override
            {
                Guard l(g_lock);
                for (auto& b : buffers)
                {
                    if (b && b->m_ref > 1)
                    {
                        Error("RESIZE_WITH_REFERENCES", "ResizeBuffers while the application still holds back buffer references");
                        return DXGI_ERROR_INVALID_CALL;
                    }
                }
                for (auto& b : buffers) if (b) { b->Release(); b = nullptr; }
                width = w;
                height = h;
                current = 0;
                CreateBuffers();
                return S_OK;
            }
            void OnFinalRelease() override
            {
                for (auto& b : buffers) if (b) b->Release();
                delete this;
            }
        };

        struct Factory : Stub_IDXGIFactory4
        {
            HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                                             IDXGIOutput*, IDXGISwapChain1** out) override
            {
                Guard l(g_lock);
                auto* sc = new SwapChain();
                sc->width = d->Width;
                sc->height = d->Height;
                sc->CreateBuffers();
                *out = sc;
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND, UINT) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID, REFIID, void** out) override { *out = nullptr; return E_FAIL; }
        };

        struct Debug : Stub_ID3D12Debug
        {
            void STDMETHODCALLTYPE EnableDebugLayer() override {}
        };

        // ---------------------------------------------------------------- device
        Resource* NewResource(const D3D12_RESOURCE_DESC& d, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state)
        {
            auto* r = new Resource();
            r->id = g.nextResourceId++;
            r->desc = d;
            r->heap = heap;
            r->state = state;
            uint64_t size;
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) size = d.Width;
            else
            {
                FormatInfo fi = Info(d.Format);
                size = 0;
                for (uint32_t m = 0; m < r->Mips(); m++)
                {
                    uint64_t w = std::max<uint64_t>(1, d.Width >> m), h = std::max<uint64_t>(1, d.Height >> m);
                    size += ((w + fi.block - 1) / fi.block) * ((h + fi.block - 1) / fi.block) * fi.bytes;
                }
                size *= d.DepthOrArraySize;
            }
            r->size = std::max<uint64_t>(size, 1);
            r->va = g.nextVa;
            g.nextVa += (r->size + 0xFFFF) & ~0xFFFFull;
            if (heap != D3D12_HEAP_TYPE_DEFAULT) r->memory.resize(size_t(d.Width));
            else
            {
                g.defaultBytes += r->size;
                if (g.defaultBytes > g.peakDefaultBytes + (64ull << 20))
                {
                    g.peakDefaultBytes = g.defaultBytes;
                    LOGI("D3D12CHECK: %llu MB in default-heap resources (%zu live resources)", (unsigned long long)(g.defaultBytes >> 20), g.live.size() + 1);
                }
            }
            g.live[r->id] = r;
            g.byVa[r->va] = r;
            return r;
        }

        struct Device : Stub_ID3D12Device
        {
            HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC*, REFIID riid, void** out) override
            {
                auto* q = new CommandQueue();
                HRESULT hr = q->QueryInterface(riid, out);
                q->Release();
                return hr;
            }
            HRESULT STDMETHODCALLTYPE CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE, REFIID riid, void** out) override
            {
                auto* a = new CommandAllocator();
                HRESULT hr = a->QueryInterface(riid, out);
                a->Release();
                return hr;
            }
            HRESULT STDMETHODCALLTYPE CreateCommandList(UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID riid, void** out) override
            {
                Guard l(g_lock);
                auto* cl = new CommandList();
                cl->Reset(a, p);
                HRESULT hr = cl->QueryInterface(riid, out);
                cl->Release();
                return hr;
            }
            HRESULT STDMETHODCALLTYPE CreateFence(UINT64 initial, D3D12_FENCE_FLAGS, REFIID riid, void** out) override
            {
                auto* f = new Fence();
                f->completed = initial;
                HRESULT hr = f->QueryInterface(riid, out);
                f->Release();
                return hr;
            }
            HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID riid, void** out) override
            {
                Guard l(g_lock);
                if (d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && d->NumDescriptors > 2048)
                { Error("HEAP_TOO_LARGE", "shader-visible sampler heap with %u descriptors (max 2048)", d->NumDescriptors); return E_INVALIDARG; }
                if (d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && d->NumDescriptors > 1000000)
                { Error("HEAP_TOO_LARGE", "shader-visible view heap with %u descriptors (tier 1/2 max 1000000)", d->NumDescriptors); return E_INVALIDARG; }
                if ((d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) && (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
                { Error("HEAP_FLAGS", "RTV/DSV heap cannot be shader visible"); return E_INVALIDARG; }
                auto* h = new DescHeap();
                h->desc = *d;
                h->slots.resize(d->NumDescriptors);
                h->index = uint32_t(g.heaps.size());
                g.heaps.push_back(h);
                HRESULT hr = h->QueryInterface(riid, out);
                h->Release();
                return hr;
            }
            UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE) override { return kIncrement; }

            HRESULT STDMETHODCALLTYPE CreateRootSignature(UINT, const void* data, SIZE_T size, REFIID riid, void** out) override
            {
                Guard l(g_lock);
                uint32_t index;
                if (size != 8 || memcmp(data, "WRS", 3) != 0) return E_INVALIDARG;
                memcpy(&index, static_cast<const uint8_t*>(data) + 4, 4);
                if (index >= g_serialized.size()) return E_INVALIDARG;
                auto* r = new RootSignature();
                r->params = g_serialized[index]->params;
                HRESULT hr = r->QueryInterface(riid, out);
                r->Release();
                return hr;
            }

            HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID riid, void** out) override
            {
                Guard l(g_lock);
                if (!d->pRootSignature) { Error("PSO_NO_ROOT", "pipeline without root signature"); return E_INVALIDARG; }
                if (!d->VS.pShaderBytecode || !d->VS.BytecodeLength) { Error("PSO_NO_VS", "pipeline without vertex shader"); return E_INVALIDARG; }
                auto checkShader = [](const D3D12_SHADER_BYTECODE& b, const char* prefix) {
                    if (!b.pShaderBytecode) return true;
                    const char* p = static_cast<const char*>(b.pShaderBytecode);
                    return b.BytecodeLength > 12 && memcmp(p, "WOLFDXBC", 8) == 0 && strncmp(p + 8, prefix, 2) == 0;
                };
                if (!checkShader(d->VS, "vs") || !checkShader(d->PS, "ps") || !checkShader(d->GS, "gs"))
                { Error("PSO_BAD_BYTECODE", "pipeline with bytecode of the wrong stage"); return E_INVALIDARG; }
                if (d->NumRenderTargets > 8) { Error("PSO_RTV_COUNT", "%u render targets", d->NumRenderTargets); return E_INVALIDARG; }
                for (UINT i = 0; i < d->NumRenderTargets; i++)
                    if (d->RTVFormats[i] == DXGI_FORMAT_UNKNOWN) { Error("PSO_RTV_FORMAT", "render target %u format UNKNOWN", i); return E_INVALIDARG; }
                if (d->SampleDesc.Count != 1) Error("PSO_MSAA", "sample count %u", d->SampleDesc.Count);
                if ((d->GS.pShaderBytecode != nullptr) && d->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE)
                    Error("PSO_GS_TOPOLOGY", "geometry shader with topology type %u", unsigned(d->PrimitiveTopologyType));
                if (d->PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED) { Error("PSO_TOPOLOGY", "undefined topology type"); return E_INVALIDARG; }
                for (UINT i = 0; i < 8; i++)
                {
                    const auto& rt = d->BlendState.RenderTarget[d->BlendState.IndependentBlendEnable ? i : 0];
                    if (rt.BlendEnable && rt.LogicOpEnable) { Error("PSO_BLEND", "blend and logic op both enabled"); return E_INVALIDARG; }
                    if (rt.BlendEnable && (rt.SrcBlendAlpha == D3D12_BLEND_SRC_COLOR || rt.SrcBlendAlpha == D3D12_BLEND_INV_SRC_COLOR ||
                                           rt.DestBlendAlpha == D3D12_BLEND_DEST_COLOR || rt.DestBlendAlpha == D3D12_BLEND_INV_DEST_COLOR ||
                                           rt.SrcBlendAlpha == D3D12_BLEND_DEST_COLOR || rt.SrcBlendAlpha == D3D12_BLEND_INV_DEST_COLOR ||
                                           rt.DestBlendAlpha == D3D12_BLEND_SRC_COLOR || rt.DestBlendAlpha == D3D12_BLEND_INV_SRC_COLOR))
                    { Error("PSO_BLEND_ALPHA", "color blend factor used for alpha (invalid in D3D12)"); return E_INVALIDARG; }
                }
                auto* p = new PipelineState();
                p->root = UnwrapRoot(d->pRootSignature);
                p->numRtv = d->NumRenderTargets;
                memcpy(p->rtv, d->RTVFormats, sizeof(p->rtv));
                p->dsv = d->DSVFormat;
                p->topologyType = d->PrimitiveTopologyType;
                p->gs = d->GS.pShaderBytecode != nullptr;
                HRESULT hr = p->QueryInterface(riid, out);
                p->Release();
                return hr;
            }

            HRESULT STDMETHODCALLTYPE CreateCommittedResource(const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC* d,
                                                              D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out) override
            {
                Guard l(g_lock);
                if (out) *out = nullptr;
                const char* bad = nullptr;
                FormatInfo fi = Info(d->Format);
                if (d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                {
                    if (!d->Width || d->Height != 1 || d->DepthOrArraySize != 1 || d->MipLevels != 1 || d->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) bad = "invalid buffer description";
                }
                else
                {
                    uint32_t maxMips = 1;
                    while ((std::max<uint64_t>(d->Width, d->Height) >> maxMips) > 0) maxMips++;
                    if (!d->Width || !d->Height || !d->DepthOrArraySize) bad = "zero size";
                    else if (d->Width > 16384 || d->Height > 16384) bad = "texture larger than 16384";
                    else if (d->MipLevels > maxMips) bad = "more mip levels than the size allows";
                    else if (fi.block > 1 && (d->Width % 4 || d->Height % 4)) bad = "block-compressed size not a multiple of 4";
                    else if ((d->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && (fi.block > 1 || fi.depth)) bad = "render target flag on non-renderable format";
                    else if ((d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !(fi.depth || d->Format == DXGI_FORMAT_R24G8_TYPELESS || d->Format == DXGI_FORMAT_R32_TYPELESS))
                        bad = "depth flag on non-depth format";
                    else if (d->Format == DXGI_FORMAT_UNKNOWN) bad = "format UNKNOWN";
                }
                if (hp->Type == D3D12_HEAP_TYPE_UPLOAD && state != D3D12_RESOURCE_STATE_GENERIC_READ) bad = "upload heap resource must start in GENERIC_READ";
                if (hp->Type == D3D12_HEAP_TYPE_READBACK && state != D3D12_RESOURCE_STATE_COPY_DEST) bad = "readback heap resource must start in COPY_DEST";
                if (clear && !(d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) bad = "clear value on a resource that is not a render/depth target";
                if (bad)
                {
                    Error("BAD_RESOURCE", "CreateCommittedResource %ux%u x%u mips %u fmt %u flags %x: %s", unsigned(d->Width), d->Height, d->DepthOrArraySize,
                          d->MipLevels, unsigned(d->Format), unsigned(d->Flags), bad);
                    return E_INVALIDARG;
                }
                Resource* r = NewResource(*d, hp->Type, state);
                HRESULT hr = r->QueryInterface(riid, out);
                r->Release();
                return hr;
            }

            void WriteView(uint64_t ptr, D3D12_DESCRIPTOR_HEAP_TYPE type, const Slot& v, const char* what)
            {
                DescHeap* h = nullptr;
                Slot* s = FindSlot(ptr, type, what, &h);
                if (!s) return;
                if (h->Visible() && InFlight(s->lastUse))
                    Error("DESCRIPTOR_OVERWRITE_IN_USE", "%s writes a shader-visible descriptor that session %llu may still read", what, (unsigned long long)s->lastUse);
                uint64_t lastUse = s->lastUse;
                *s = v;
                s->lastUse = lastUse;
            }

            void STDMETHODCALLTYPE CreateShaderResourceView(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override
            {
                Guard l(g_lock);
                Slot v;
                if (!res)
                {
                    if (!d) { Error("SRV_NULL", "CreateShaderResourceView(null, null)"); return; }
                    v.kind = Kind::NullSrv;
                    v.dimension = d->ViewDimension;
                    WriteView(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, v, "CreateShaderResourceView");
                    return;
                }
                Resource* r = Unwrap(res);
                if (!Live(r->id)) { Error("VIEW_OF_DEAD_RESOURCE", "SRV of a released resource"); return; }
                DXGI_FORMAT fmt = d ? d->Format : r->desc.Format;
                if (!d && Info(r->desc.Format).typeless) Error("SRV_TYPELESS", "SRV without description on typeless %s", r->Describe().c_str());
                if (r->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) Error("SRV_DENIED", "SRV on %s with DENY_SHADER_RESOURCE", r->Describe().c_str());
                if (d)
                {
                    uint32_t mips = 0;
                    switch (d->ViewDimension)
                    {
                    case D3D12_SRV_DIMENSION_TEXTURE2D: mips = d->Texture2D.MipLevels; break;
                    case D3D12_SRV_DIMENSION_TEXTURECUBE:
                        mips = d->TextureCube.MipLevels;
                        if (r->desc.DepthOrArraySize < 6 || r->desc.Width != r->desc.Height) Error("SRV_CUBE", "cube SRV on %s", r->Describe().c_str());
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE3D:
                        mips = d->Texture3D.MipLevels;
                        if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) Error("SRV_DIMENSION", "3D SRV on %s", r->Describe().c_str());
                        break;
                    case D3D12_SRV_DIMENSION_BUFFER:
                        if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) Error("SRV_DIMENSION", "buffer SRV on %s", r->Describe().c_str());
                        else if ((d->Buffer.FirstElement + d->Buffer.NumElements) * 4 > r->desc.Width) Error("SRV_BUFFER_RANGE", "buffer SRV past the end");
                        break;
                    default: break;
                    }
                    if (mips != 0xFFFFFFFFu && mips > r->Mips()) Error("SRV_MIPS", "SRV with %u mips on %s", mips, r->Describe().c_str());
                    if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && !CopyCompatible(fmt, r->desc.Format) &&
                        !(fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS && r->desc.Format == DXGI_FORMAT_R24G8_TYPELESS))
                        Error("SRV_FORMAT", "SRV format %u on resource format %u", unsigned(fmt), unsigned(r->desc.Format));
                }
                v.kind = Kind::Srv;
                v.resource = r->id;
                v.format = fmt;
                v.dimension = d ? d->ViewDimension : 0;
                WriteView(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, v, "CreateShaderResourceView");
            }

            void STDMETHODCALLTYPE CreateRenderTargetView(ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override
            {
                Guard l(g_lock);
                if (!res) { Error("RTV_NULL", "null RTV"); return; }
                Resource* r = Unwrap(res);
                if (!Live(r->id)) { Error("VIEW_OF_DEAD_RESOURCE", "RTV of a released resource"); return; }
                if (!(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) Error("RTV_WITHOUT_FLAG", "RTV on %s", r->Describe().c_str());
                DXGI_FORMAT fmt = d ? d->Format : r->desc.Format;
                if (Info(fmt).typeless) Error("RTV_TYPELESS", "RTV with typeless format on %s", r->Describe().c_str());
                Slot v;
                v.kind = Kind::Rtv;
                v.resource = r->id;
                v.format = fmt;
                WriteView(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, v, "CreateRenderTargetView");
            }

            void STDMETHODCALLTYPE CreateDepthStencilView(ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override
            {
                Guard l(g_lock);
                if (!res) { Error("DSV_NULL", "null DSV"); return; }
                Resource* r = Unwrap(res);
                if (!Live(r->id)) { Error("VIEW_OF_DEAD_RESOURCE", "DSV of a released resource"); return; }
                if (!(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) Error("DSV_WITHOUT_FLAG", "DSV on %s", r->Describe().c_str());
                Slot v;
                v.kind = Kind::Dsv;
                v.resource = r->id;
                v.format = d ? d->Format : r->desc.Format;
                WriteView(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, v, "CreateDepthStencilView");
            }

            void STDMETHODCALLTYPE CreateSampler(const D3D12_SAMPLER_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override
            {
                Guard l(g_lock);
                if ((d->Filter == D3D12_FILTER_ANISOTROPIC || d->Filter == D3D12_FILTER_COMPARISON_ANISOTROPIC) && (d->MaxAnisotropy < 1 || d->MaxAnisotropy > 16))
                    Error("SAMPLER_ANISO", "anisotropic sampler with MaxAnisotropy %u", d->MaxAnisotropy);
                if (d->MinLOD > d->MaxLOD) Error("SAMPLER_LOD", "MinLOD %g > MaxLOD %g", d->MinLOD, d->MaxLOD);
                Slot v;
                v.kind = Kind::Sampler;
                WriteView(h.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, v, "CreateSampler");
            }

            void CopyOne(uint64_t dst, uint64_t src, D3D12_DESCRIPTOR_HEAP_TYPE type)
            {
                DescHeap* sh = nullptr;
                Slot* s = FindSlot(src, type, "CopyDescriptors source", &sh);
                if (!s) return;
                if (sh->Visible()) Error("COPY_FROM_VISIBLE_HEAP", "CopyDescriptors source is in a shader-visible heap");
                if (s->kind == Kind::Empty) Error("COPY_EMPTY_DESCRIPTOR", "CopyDescriptors copies a descriptor that was never written");
                if ((s->kind == Kind::Srv || s->kind == Kind::Rtv || s->kind == Kind::Dsv) && !Live(s->resource))
                    Error("COPY_DESCRIPTOR_OF_DEAD_RESOURCE", "CopyDescriptors copies a view of released %s", DeadName(s->resource).c_str());
                WriteView(dst, type, *s, "CopyDescriptors");
            }

            void STDMETHODCALLTYPE CopyDescriptors(UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns,
                                                   const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE type) override
            {
                Guard l(g_lock);
                // flatten both sides
                std::vector<uint64_t> d, s;
                for (UINT i = 0; i < nd; i++) for (UINT k = 0; k < (dsz ? dsz[i] : 1); k++) d.push_back(ds[i].ptr + uint64_t(k) * kIncrement);
                for (UINT i = 0; i < ns; i++) for (UINT k = 0; k < (ssz ? ssz[i] : 1); k++) s.push_back(ss[i].ptr + uint64_t(k) * kIncrement);
                if (d.size() != s.size()) { Error("COPY_DESCRIPTORS_COUNT", "CopyDescriptors %zu destinations, %zu sources", d.size(), s.size()); return; }
                for (size_t i = 0; i < d.size(); i++) CopyOne(d[i], s[i], type);
            }
            void STDMETHODCALLTYPE CopyDescriptorsSimple(UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) override
            {
                Guard l(g_lock);
                for (UINT i = 0; i < n; i++) CopyOne(dst.ptr + uint64_t(i) * kIncrement, src.ptr + uint64_t(i) * kIncrement, type);
            }

            HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { Guard l(g_lock); return g.removedReason; }
            LUID STDMETHODCALLTYPE GetAdapterLuid() override { return {}; }
            HRESULT STDMETHODCALLTYPE SetName(const WCHAR*) override { return S_OK; }
        };

        // ---------------------------------------------------------------- shader compiler stand-in
        HRESULT WINAPI FakeCompile(const void* data, SIZE_T size, const char*, const D3D_SHADER_MACRO*, ID3DInclude*, const char* entry,
                                   const char* target, UINT, UINT, ID3DBlob** code, ID3DBlob** errors)
        {
            if (errors) *errors = nullptr;
            if (!data || !size || !entry || !target) return E_INVALIDARG;
            std::string out = std::string("WOLFDXBC") + target;
            out.resize(16, ' ');
            out.append(static_cast<const char*>(data), size);
            *code = MakeBlob(out.data(), out.size());
            return S_OK;
        }
        HRESULT WINAPI FakeCreateBlob(SIZE_T size, ID3DBlob** out)
        {
            auto* b = new Blob();
            b->data.resize(size);
            *out = b;
            return S_OK;
        }
    }

    // ------------------------------------------------------------------ Win32 helpers
    HANDLE CreateEvent() { return new Event(); }
    void CloseEvent(HANDLE h) { delete static_cast<Event*>(h); }
    uint32_t WaitEvent(HANDLE h, uint32_t)
    {
        Guard l(g_lock);
        auto* e = static_cast<Event*>(h);
        if (!e->signaled) { Error("WAIT_UNSIGNALED_EVENT", "WaitForSingleObject on an event no fence will set"); return WAIT_TIMEOUT; }
        e->signaled = false;
        return WAIT_OBJECT_0;
    }
    void* CompilerProc(const char* name)
    {
        if (!strcmp(name, "D3DCompile")) return reinterpret_cast<void*>(&FakeCompile);
        if (!strcmp(name, "D3DCreateBlob")) return reinterpret_cast<void*>(&FakeCreateBlob);
        return nullptr;
    }
    void WindowSize(uint32_t& w, uint32_t& h) { w = 1280; h = 720; }

    void StubWarn(const char* iface, const char* method)
    {
        Guard l(g_lock);
        Error("UNIMPLEMENTED", "%s::%s is not implemented by the checker", iface, method);
    }

    void Summary()
    {
        Guard l(g_lock);
        LOGI("D3D12CHECK summary: %llu presents, %llu problems, device %s, %zu live resources (%llu MB default heap)",
             (unsigned long long)g.presents, (unsigned long long)g.totalErrors, g.removed ? "REMOVED" : "ok", g.live.size(),
             (unsigned long long)(g.defaultBytes >> 20));
        for (auto& [k, n] : g.errors) LOGI("D3D12CHECK   %-40s %llu", k.c_str(), (unsigned long long)n);
    }
}

// ---------------------------------------------------------------------- exported entry points
using namespace wolf::d3d12check;

BOOL QueryPerformanceCounter(LARGE_INTEGER* v)
{
    v->QuadPart = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return 1;
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER* v) { v->QuadPart = 1000000000ll; return 1; }

FILE* _wfopen(const char* path, const wchar_t* mode)
{
    char m[8] = {};
    for (int i = 0; i < 7 && mode[i]; i++) m[i] = char(mode[i]);
    return fopen(path, m);
}

HRESULT WINAPI CreateDXGIFactory2(UINT, REFIID riid, void** out)
{
    auto* f = new Factory();
    HRESULT hr = f->QueryInterface(riid, out);
    f->Release();
    return hr;
}

HRESULT WINAPI D3D12CreateDevice(IUnknown*, D3D_FEATURE_LEVEL, REFIID riid, void** out)
{
    LOGI("D3D12CHECK: validating D3D12 stand-in active (nothing is drawn)");
    auto* d = new Device();
    HRESULT hr = d->QueryInterface(riid, out);
    d->Release();
    return hr;
}

HRESULT WINAPI D3D12GetDebugInterface(REFIID riid, void** out)
{
    auto* d = new Debug();
    HRESULT hr = d->QueryInterface(riid, out);
    d->Release();
    return hr;
}

HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* d, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob** blob, ID3DBlob** errors)
{
    Guard l(g_lock);
    if (errors) *errors = nullptr;
    auto sr = std::make_unique<SerializedRoot>();
    for (UINT i = 0; i < d->NumParameters; i++)
    {
        RootSignature::Param p;
        p.type = d->pParameters[i].ParameterType;
        if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
        {
            const auto& t = d->pParameters[i].DescriptorTable;
            p.ranges.assign(t.pDescriptorRanges, t.pDescriptorRanges + t.NumDescriptorRanges);
            bool hasSampler = false, hasView = false;
            for (auto& r : p.ranges) (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? hasSampler : hasView) = true;
            if (hasSampler && hasView) { Error("ROOT_MIXED_TABLE", "descriptor table mixes samplers and views"); return E_INVALIDARG; }
        }
        if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) p.constants = d->pParameters[i].Constants.Num32BitValues;
        sr->params.push_back(std::move(p));
    }
    uint32_t index = uint32_t(g_serialized.size());
    g_serialized.push_back(std::move(sr));
    uint8_t bytes[8] = { 'W', 'R', 'S', 0 };
    memcpy(bytes + 4, &index, 4);
    *blob = MakeBlob(bytes, 8);
    return S_OK;
}
