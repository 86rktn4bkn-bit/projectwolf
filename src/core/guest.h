// Guest memory access helpers (Xbox 360 is big-endian, 32-bit addresses).
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <atomic>

#include <ppc_config.h>
#include <ppc_context.h>

namespace wolf
{
    extern uint8_t* g_base;

    inline uint16_t ByteSwap(uint16_t v) { return __builtin_bswap16(v); }
    inline uint32_t ByteSwap(uint32_t v) { return __builtin_bswap32(v); }
    inline uint64_t ByteSwap(uint64_t v) { return __builtin_bswap64(v); }

    // A big-endian value stored in guest memory.
    template <typename T>
    struct be
    {
        T raw;

        static T Swap(T v)
        {
            if constexpr (sizeof(T) == 1) return v;
            else if constexpr (sizeof(T) == 2) { uint16_t x; memcpy(&x, &v, 2); x = __builtin_bswap16(x); memcpy(&v, &x, 2); return v; }
            else if constexpr (sizeof(T) == 4) { uint32_t x; memcpy(&x, &v, 4); x = __builtin_bswap32(x); memcpy(&v, &x, 4); return v; }
            else { uint64_t x; memcpy(&x, &v, 8); x = __builtin_bswap64(x); memcpy(&v, &x, 8); return v; }
        }

        be() = default;
        be(T v) : raw(Swap(v)) {}
        operator T() const { return Swap(raw); }
        be& operator=(T v) { raw = Swap(v); return *this; }
        T get() const { return Swap(raw); }
    };

    inline void* Host(uint32_t guest) { return g_base + guest; }
    template <typename T> inline T* HostAs(uint32_t guest) { return reinterpret_cast<T*>(g_base + guest); }
    inline uint32_t GuestAddr(const void* host) { return uint32_t(reinterpret_cast<const uint8_t*>(host) - g_base); }

    inline uint8_t  Load8(uint32_t a)  { return g_base[a]; }
    inline uint16_t Load16(uint32_t a) { uint16_t v; memcpy(&v, g_base + a, 2); return __builtin_bswap16(v); }
    inline uint32_t Load32(uint32_t a) { uint32_t v; memcpy(&v, g_base + a, 4); return __builtin_bswap32(v); }
    inline uint64_t Load64(uint32_t a) { uint64_t v; memcpy(&v, g_base + a, 8); return __builtin_bswap64(v); }
    inline void Store8(uint32_t a, uint8_t v)   { g_base[a] = v; }
    inline void Store16(uint32_t a, uint16_t v) { v = __builtin_bswap16(v); memcpy(g_base + a, &v, 2); }
    inline void Store32(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(g_base + a, &v, 4); }
    inline void Store64(uint32_t a, uint64_t v) { v = __builtin_bswap64(v); memcpy(g_base + a, &v, 8); }
    inline float LoadF32(uint32_t a) { uint32_t v = Load32(a); float f; memcpy(&f, &v, 4); return f; }
    inline void StoreF32(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); Store32(a, v); }

    inline std::atomic<uint32_t>* Atomic32(uint32_t a) { return reinterpret_cast<std::atomic<uint32_t>*>(g_base + a); }

    // Reads a NUL terminated guest C string.
    inline std::string LoadString(uint32_t a, size_t max = 4096)
    {
        if (a == 0) return {};
        std::string s;
        for (size_t i = 0; i < max; i++)
        {
            char c = char(g_base[a + i]);
            if (!c) break;
            s.push_back(c);
        }
        return s;
    }

    // X_ANSI_STRING { be16 length; be16 maximum_length; be32 buffer; }
    inline std::string LoadAnsiString(uint32_t strPtr)
    {
        if (strPtr == 0) return {};
        uint16_t len = Load16(strPtr);
        uint32_t buf = Load32(strPtr + 4);
        if (!buf) return {};
        return std::string(reinterpret_cast<const char*>(g_base + buf), len);
    }

    // Big-endian UTF-16 string helpers
    inline std::u16string LoadWString(uint32_t a, size_t max = 4096)
    {
        std::u16string s;
        if (!a) return s;
        for (size_t i = 0; i < max; i++)
        {
            char16_t c = char16_t(Load16(a + uint32_t(i * 2)));
            if (!c) break;
            s.push_back(c);
        }
        return s;
    }

    inline void StoreWString(uint32_t a, const std::u16string& s, size_t maxChars)
    {
        size_t n = std::min(s.size(), maxChars ? maxChars - 1 : 0);
        for (size_t i = 0; i < n; i++) Store16(a + uint32_t(i * 2), uint16_t(s[i]));
        if (maxChars) Store16(a + uint32_t(n * 2), 0);
    }

    inline std::string Narrow(const std::u16string& s)
    {
        std::string r;
        for (char16_t c : s) r.push_back(c < 0x80 ? char(c) : '?');
        return r;
    }

    inline std::u16string Widen(const std::string& s)
    {
        std::u16string r;
        for (char c : s) r.push_back(char16_t(uint8_t(c)));
        return r;
    }

    // Calls a recompiled guest function with the given context.
    inline void GuestCall(uint32_t address, PPCContext& ctx)
    {
        PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, address);
        fn(ctx, g_base);
    }
}
