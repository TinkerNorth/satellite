// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC's own sound, as what plays on it now.
#pragma once

#include "core/screen/picture_port.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace satellite::screen {

inline constexpr size_t PC_SOUND_CHANNELS = 2;
inline constexpr size_t PC_SOUND_BLOCK_FRAMES = AUDIO_SAMPLE_RATE / (1'000'000 / AUDIO_FRAME_US);
inline constexpr size_t PC_SOUND_BLOCK_SAMPLES = PC_SOUND_BLOCK_FRAMES * PC_SOUND_CHANNELS;

// Interleaved stereo at 48 kHz, one AUDIO_FRAME_US long, full scale at 1.0.
using PcSoundBlock = std::span<const float, PC_SOUND_BLOCK_SAMPLES>;

// Called on the port's own thread, under the picture sink's rules.
class ISoundSink {
  public:
    virtual ~ISoundSink() = default;
    // `capturedAt` is when the block's first sample played.
    virtual void onSound(PcSoundBlock block,
                         std::chrono::steady_clock::time_point capturedAt) noexcept = 0;
    virtual void onSoundFailed(int64_t code) noexcept = 0;
};

struct SoundSupport {
    MediaFault fault = MediaFault::NotSupported;
    std::string detail; // the platform's own words, for the operator
    int64_t code = 0;   // and its number, for the log
};

struct SoundStartResult {
    bool started = false;
    std::string detail; // as in SoundSupport
    int64_t code = 0;
};

// Control calls only, one thread at a time.
class ISoundPort {
  public:
    virtual ~ISoundPort() = default;
    virtual SoundSupport support() = 0;
    virtual SoundStartResult start(ISoundSink& sink) = 0;
    // The sink is not called again once this returns. Harmless when not started.
    virtual void stop() = 0;
};

} // namespace satellite::screen
