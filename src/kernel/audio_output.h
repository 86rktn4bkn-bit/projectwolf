// Host audio output (WASAPI on Windows, measuring only elsewhere).
#pragma once

#include <cstdint>
#include <cstddef>

namespace wolf
{
    struct AudioOutputStats
    {
        uint64_t frames = 0, nonSilentFrames = 0, droppedFrames = 0;
        float peak = 0;     // since the last reset
        size_t queued = 0;
    };

    void AudioOutputStart();
    void AudioOutputStop();
    // one XAudio render driver frame: 6 channels x 256 samples, big-endian float, planar
    void AudioOutputSubmit(const uint8_t* bigEndianPlanar6);
    size_t AudioOutputQueued();
    void AudioOutputSetVolume(float volume);
    AudioOutputStats AudioOutputGetStats(bool resetPeak);
}
