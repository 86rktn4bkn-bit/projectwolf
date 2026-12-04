// Linux build of the D3D12 renderer for the D3D12 checker (WOLF_D3D12CHECK=1).
//
// The renderer source (renderer_d3d12.cpp) is compiled unchanged against the D3D12/DXGI
// declarations of vkd3d (libvkd3d-dev, headers only) and the few Win32 calls it makes are
// provided here. The D3D12 objects themselves come from d3d12check.cpp: no GPU is used, every
// call is validated (resource lifetimes, states, descriptors, copies, allocators, fences) so
// errors that remove the device on Windows show up in the Linux log with the offending call.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>

#define COBJMACROS_DISABLED
#include <vkd3d/vkd3d_windows.h>
#include <vkd3d/vkd3d_d3dcommon.h>
#include <vkd3d/vkd3d_d3d12.h>
#include <vkd3d/vkd3d_d3d12sdklayers.h>
#include <vkd3d/vkd3d_dxgi1_4.h>

#ifndef DXGI_ERROR_INVALID_CALL
#define DXGI_ERROR_INVALID_CALL ((HRESULT)0x887A0001)
#endif
#ifndef DXGI_ERROR_DEVICE_REMOVED
#define DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887A0005)
#endif
#ifndef DXGI_MWA_NO_ALT_ENTER
#define DXGI_MWA_NO_ALT_ENTER 0x2
#endif

// ------------------------------------------------------------------ Win32 basics
typedef void* HMODULE;
typedef void* FARPROC;
union LARGE_INTEGER { struct { uint32_t LowPart; int32_t HighPart; }; int64_t QuadPart; };

#ifndef WAIT_TIMEOUT
#define WAIT_TIMEOUT 258u
#endif
#ifndef WAIT_OBJECT_0
#define WAIT_OBJECT_0 0u
#endif
#ifndef INFINITE
#define INFINITE 0xFFFFFFFFu
#endif
#define CP_UTF8 65001

namespace wolf::d3d12check
{
    HANDLE CreateEvent();
    void CloseEvent(HANDLE h);
    uint32_t WaitEvent(HANDLE h, uint32_t ms);
    void* CompilerProc(const char* name);
    void WindowSize(uint32_t& w, uint32_t& h);
}

inline HANDLE CreateEventW(void*, BOOL, BOOL, const wchar_t*) { return wolf::d3d12check::CreateEvent(); }
inline BOOL CloseHandle(HANDLE h) { wolf::d3d12check::CloseEvent(h); return 1; }
inline uint32_t WaitForSingleObject(HANDLE h, uint32_t ms) { return wolf::d3d12check::WaitEvent(h, ms); }
inline BOOL GetClientRect(HWND, RECT* r)
{
    uint32_t w, h;
    wolf::d3d12check::WindowSize(w, h);
    *r = { 0, 0, LONG(w), LONG(h) };
    return 1;
}
inline HMODULE LoadLibraryW(const wchar_t*) { return reinterpret_cast<HMODULE>(uintptr_t(1)); }
inline FARPROC GetProcAddress(HMODULE, const char* name) { return wolf::d3d12check::CompilerProc(name); }
BOOL QueryPerformanceCounter(LARGE_INTEGER* v);
BOOL QueryPerformanceFrequency(LARGE_INTEGER* v);

// std::filesystem::path::c_str() is a narrow string on Linux
FILE* _wfopen(const char* path, const wchar_t* mode);

// ------------------------------------------------------------------ d3dcompiler
struct D3D_SHADER_MACRO { const char* Name; const char* Definition; };
typedef struct ID3DInclude ID3DInclude;
typedef HRESULT (WINAPI* pD3DCompile)(const void* data, SIZE_T size, const char* name, const D3D_SHADER_MACRO* defines,
                                      ID3DInclude* include, const char* entry, const char* target, UINT flags1, UINT flags2,
                                      ID3DBlob** code, ID3DBlob** errors);
#define D3DCOMPILE_DEBUG (1 << 0)
#define D3DCOMPILE_SKIP_VALIDATION (1 << 1)
#define D3DCOMPILE_SKIP_OPTIMIZATION (1 << 2)
#define D3DCOMPILE_OPTIMIZATION_LEVEL0 (1 << 14)
#define D3DCOMPILE_OPTIMIZATION_LEVEL1 0
#define D3DCOMPILE_OPTIMIZATION_LEVEL3 (1 << 15)

// ------------------------------------------------------------------ factories (d3d12check.cpp)
HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** factory);
HRESULT WINAPI D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** device);
HRESULT WINAPI D3D12GetDebugInterface(REFIID riid, void** debug);
HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc, D3D_ROOT_SIGNATURE_VERSION version,
                                           ID3DBlob** blob, ID3DBlob** errors);

// ------------------------------------------------------------------ Microsoft::WRL::ComPtr (subset)
#define IID_PPV_ARGS(pp) __uuidof(**(pp)), reinterpret_cast<void**>(pp)

namespace Microsoft::WRL
{
    template <typename T>
    class ComPtr
    {
    public:
        ComPtr() = default;
        ComPtr(std::nullptr_t) {}
        ComPtr(T* p) : m_p(p) { if (m_p) m_p->AddRef(); }
        ComPtr(const ComPtr& o) : m_p(o.m_p) { if (m_p) m_p->AddRef(); }
        ComPtr(ComPtr&& o) noexcept : m_p(o.m_p) { o.m_p = nullptr; }
        ~ComPtr() { Reset(); }
        ComPtr& operator=(const ComPtr& o) { if (this != std::addressof(o)) { if (o.m_p) o.m_p->AddRef(); Reset(); m_p = o.m_p; } return *this; }
        ComPtr& operator=(ComPtr&& o) noexcept { if (this != std::addressof(o)) { Reset(); m_p = o.m_p; o.m_p = nullptr; } return *this; }
        ComPtr& operator=(std::nullptr_t) { Reset(); return *this; }
        T* Get() const { return m_p; }
        T* operator->() const { return m_p; }
        explicit operator bool() const { return m_p != nullptr; }
        T** operator&() { Reset(); return &m_p; }
        T** GetAddressOf() { return &m_p; }
        T** ReleaseAndGetAddressOf() { Reset(); return &m_p; }
        unsigned long Reset() { unsigned long r = 0; if (m_p) { T* p = m_p; m_p = nullptr; r = p->Release(); } return r; }
        T* Detach() { T* p = m_p; m_p = nullptr; return p; }
        template <typename U> HRESULT As(ComPtr<U>* out) const
        {
            if (!m_p) return E_POINTER;
            U* q = nullptr;
            HRESULT hr = m_p->QueryInterface(__uuidof(U), reinterpret_cast<void**>(&q));
            *out = nullptr;
            if (SUCCEEDED(hr)) { ComPtr<U> tmp; *tmp.GetAddressOf() = q; *out = std::move(tmp); }
            return hr;
        }
        template <typename U> HRESULT As(U** out) const
        {
            *out = nullptr;
            if (!m_p) return E_POINTER;
            return m_p->QueryInterface(__uuidof(U), reinterpret_cast<void**>(out));
        }
        bool operator==(std::nullptr_t) const { return m_p == nullptr; }
        bool operator!=(std::nullptr_t) const { return m_p != nullptr; }
    private:
        T* m_p = nullptr;
    };
}
