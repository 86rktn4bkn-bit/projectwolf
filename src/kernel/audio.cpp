// XAudio render driver: the title's XAudio2 engine registers a callback that must be called every
// 256 samples (48 kHz). Submitted frames are currently discarded (audio output comes later).
#include "kernel.h"
#include "../core/platform.h"

#include <thread>

namespace wolf
{
    struct AudioClient
    {
        uint32_t callback = 0, callbackArg = 0;
        bool active = false;
    };

    static AudioClient s_clients[8];
    static std::mutex s_audioLock;
    static void* s_audioThread = nullptr;
    static std::atomic<bool> s_audioRunning{ false };
    static std::atomic<uint64_t> s_framesSubmitted{ 0 };

    static void AudioThread()
    {
        ThreadCreateHelper("XAudio driver");
        auto next = std::chrono::steady_clock::now();
        while (s_audioRunning && !g_exitRequested)
        {
            next += std::chrono::microseconds(5333); // 256 samples @ 48 kHz
            std::this_thread::sleep_until(next);
            for (int i = 0; i < 8; i++)
            {
                uint32_t cb, arg;
                {
                    std::lock_guard lock(s_audioLock);
                    if (!s_clients[i].active) continue;
                    cb = s_clients[i].callback;
                    arg = s_clients[i].callbackArg;
                }
                GuestInvoke(cb, { arg });
            }
            // don't try to catch up after long stalls
            auto now = std::chrono::steady_clock::now();
            if (now - next > std::chrono::milliseconds(50)) next = now;
        }
    }

    void AudioShutdown()
    {
        s_audioRunning = false;
    }
}

using namespace wolf;

WOLF_IMPORT(XAudioRegisterRenderDriverClient)
{
    // (callback_ptr -> {callback, callback_arg}, driver_ptr)
    uint32_t cbPtr = ARG_U32(3);
    std::lock_guard lock(s_audioLock);
    for (uint32_t i = 0; i < 8; i++)
    {
        if (s_clients[i].active) continue;
        s_clients[i].callback = Load32(cbPtr);
        // The driver passes a pointer to the argument, not the argument itself.
        uint32_t wrapped = KernelAlloc(4);
        Store32(wrapped, Load32(cbPtr + 4));
        s_clients[i].callbackArg = wrapped;
        s_clients[i].active = true;
        Store32(ARG_U32(4), 0x41550000 | i);
        LOGI("XAudio render client %u: callback %08X arg %08X", i, s_clients[i].callback, s_clients[i].callbackArg);
        if (!s_audioRunning.exchange(true))
            s_audioThread = PlatformCreateThread(AudioThread, 64ull << 20);
        RET(STATUS_SUCCESS);
    }
    RET(STATUS_NO_MEMORY);
}

WOLF_IMPORT(XAudioUnregisterRenderDriverClient)
{
    uint32_t i = ARG_U32(3) & 0xFFFF;
    std::lock_guard lock(s_audioLock);
    if (i < 8) s_clients[i].active = false;
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(XAudioSubmitRenderDriverFrame)
{
    s_framesSubmitted++;
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(XAudioGetSpeakerConfig) { Store32(ARG_U32(3), 0x00010001); RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioGetVoiceCategoryVolume) { StoreF32(ARG_U32(4), 1.0f); RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioEnableDucker) { RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioGetDuckerLevel) { if (ARG_U32(3)) StoreF32(ARG_U32(3), 1.0f); RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioGetDuckerReleaseTime) { if (ARG_U32(3)) Store32(ARG_U32(3), 0); RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioGetDuckerAttackTime) { if (ARG_U32(3)) Store32(ARG_U32(3), 0); RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioGetDuckerHoldTime) { if (ARG_U32(3)) Store32(ARG_U32(3), 0); RET(STATUS_SUCCESS); }
WOLF_IMPORT(XAudioGetDuckerThreshold) { if (ARG_U32(3)) StoreF32(ARG_U32(3), 0.0f); RET(STATUS_SUCCESS); }

// XMA hardware contexts (decoding is not implemented yet)
WOLF_IMPORT(XMACreateContext)
{
    uint32_t c = g_physicalHeap.Alloc(0x40, 0x100);
    Store32(ARG_U32(3), c);
    RET(STATUS_SUCCESS);
}

WOLF_IMPORT(XMAReleaseContext)
{
    g_physicalHeap.Free(ARG_U32(3) & ~0xFFu);
    RET(STATUS_SUCCESS);
}
