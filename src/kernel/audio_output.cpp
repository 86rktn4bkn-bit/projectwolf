// Host audio output for the XAudio render driver frames.
// The title's XAudio2 mixes in software and hands us 256-sample frames of 6 channels
// (big-endian float, one block of 256 samples per channel). They are converted to stereo float
// and played with WASAPI on Windows; elsewhere they are only measured (for tests).
#include "audio_output.h"
#include "../core/log.h"

#include <mutex>
#include <deque>
#include <vector>
#include <atomic>
#include <cmath>
#include <cstring>
#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <thread>
#endif

namespace wolf
{
    namespace
    {
        constexpr uint32_t kFrameSamples = 256;
        constexpr size_t kMaxQueuedFrames = 24;     // ~128 ms, older frames are dropped

        std::mutex s_lock;
        std::deque<std::vector<float>> s_queue;     // stereo, interleaved
        std::atomic<bool> s_outputRunning{ false };
        std::atomic<float> s_volume{ 1.0f };
        float s_peak = 0;
        uint64_t s_frames = 0, s_nonSilent = 0, s_dropped = 0;

#ifdef _WIN32
        // GUIDs spelled out so no uuid library is needed
        const CLSID kClsidEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
        const IID kIidEnumerator = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
        const IID kIidAudioClient = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
        const IID kIidRenderClient = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };

        void OutputThread()
        {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IMMDeviceEnumerator* enumerator = nullptr;
            IMMDevice* device = nullptr;
            IAudioClient* client = nullptr;
            IAudioRenderClient* render = nullptr;
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            bool ok = false;
            do
            {
                if (FAILED(CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator, reinterpret_cast<void**>(&enumerator)))) break;
                if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) break;
                if (FAILED(device->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client)))) break;
                WAVEFORMATEX fmt{};
                fmt.wFormatTag = 3;   // WAVE_FORMAT_IEEE_FLOAT
                fmt.nChannels = 2;
                fmt.nSamplesPerSec = 48000;
                fmt.wBitsPerSample = 32;
                fmt.nBlockAlign = 8;
                fmt.nAvgBytesPerSec = 48000 * 8;
                DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | 0x80000000 /* AUTOCONVERTPCM */ | 0x08000000 /* SRC_DEFAULT_QUALITY */;
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000 /* 40 ms */, 0, &fmt, nullptr);
                if (FAILED(hr)) { LOGW("Audio: IAudioClient::Initialize failed (0x%08X)", unsigned(hr)); break; }
                client->SetEventHandle(event);
                if (FAILED(client->GetService(kIidRenderClient, reinterpret_cast<void**>(&render)))) break;
                ok = SUCCEEDED(client->Start());
            } while (false);

            if (!ok)
            {
                LOGW("Audio: no WASAPI output, sound stays silent");
            }
            else
            {
                LOGI("Audio: WASAPI output started (48 kHz stereo)");
                UINT32 bufferFrames = 0;
                client->GetBufferSize(&bufferFrames);
                std::vector<float> pending;
                size_t pendingPos = 0;
                while (s_outputRunning)
                {
                    WaitForSingleObject(event, 100);
                    UINT32 padding = 0;
                    if (FAILED(client->GetCurrentPadding(&padding))) break;
                    UINT32 free = bufferFrames - padding;
                    if (!free) continue;
                    BYTE* data = nullptr;
                    if (FAILED(render->GetBuffer(free, &data))) break;
                    auto* out = reinterpret_cast<float*>(data);
                    UINT32 written = 0;
                    float vol = s_volume;
                    while (written < free)
                    {
                        if (pendingPos >= pending.size())
                        {
                            std::lock_guard g(s_lock);
                            if (s_queue.empty()) break;
                            pending = std::move(s_queue.front());
                            s_queue.pop_front();
                            pendingPos = 0;
                        }
                        UINT32 n = std::min<UINT32>(free - written, UINT32((pending.size() - pendingPos) / 2));
                        for (UINT32 i = 0; i < n * 2; i++) out[written * 2 + i] = pending[pendingPos + i] * vol;
                        pendingPos += size_t(n) * 2;
                        written += n;
                    }
                    // underrun: fill with silence rather than stalling the device
                    for (UINT32 i = written * 2; i < free * 2; i++) out[i] = 0.0f;
                    render->ReleaseBuffer(free, 0);
                }
                client->Stop();
            }
            if (render) render->Release();
            if (client) client->Release();
            if (device) device->Release();
            if (enumerator) enumerator->Release();
            CloseHandle(event);
            CoUninitialize();
        }
#endif
    }

    void AudioOutputStart()
    {
#ifdef _WIN32
        if (s_outputRunning.exchange(true)) return;
        std::thread(OutputThread).detach();
#endif
    }

    void AudioOutputStop()
    {
        s_outputRunning = false;
    }

    void AudioOutputSubmit(const uint8_t* bigEndianPlanar6)
    {
        // 6 channels (FL FR C LFE BL BR), 256 samples each -> stereo
        auto ch = [&](uint32_t c, uint32_t i) {
            uint32_t raw;
            memcpy(&raw, bigEndianPlanar6 + (size_t(c) * kFrameSamples + i) * 4, 4);
            raw = __builtin_bswap32(raw);
            float f;
            memcpy(&f, &raw, 4);
            return std::isfinite(f) ? f : 0.0f;
        };
        std::vector<float> stereo(kFrameSamples * 2);
        float peak = 0;
        for (uint32_t i = 0; i < kFrameSamples; i++)
        {
            float fl = ch(0, i), fr = ch(1, i), c = ch(2, i), bl = ch(4, i), br = ch(5, i);
            float l = fl + 0.707f * c + 0.707f * bl;
            float r = fr + 0.707f * c + 0.707f * br;
            l = std::clamp(l, -1.0f, 1.0f);
            r = std::clamp(r, -1.0f, 1.0f);
            stereo[i * 2] = l;
            stereo[i * 2 + 1] = r;
            peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
        }
        std::lock_guard g(s_lock);
        s_frames++;
        if (peak > 1e-4f) s_nonSilent++;
        s_peak = std::max(s_peak, peak);
        if (!s_outputRunning) return;   // no device (tests): only measure
        s_queue.push_back(std::move(stereo));
        while (s_queue.size() > kMaxQueuedFrames) { s_queue.pop_front(); s_dropped++; }
    }

    size_t AudioOutputQueued()
    {
        std::lock_guard g(s_lock);
        return s_queue.size();
    }

    void AudioOutputSetVolume(float v) { s_volume = v; }

    AudioOutputStats AudioOutputGetStats(bool reset)
    {
        std::lock_guard g(s_lock);
        AudioOutputStats st{ s_frames, s_nonSilent, s_dropped, s_peak, s_queue.size() };
        if (reset) s_peak = 0;
        return st;
    }
}
