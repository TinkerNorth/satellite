// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC's own sound, as what plays on it now.
#pragma once

#include "core/screen/picture_port.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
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

// Why the PC's sound cannot be taken, as PictureReason says it of the screen.
enum class SoundReason : uint8_t {
    None,
    NotOnThisSystem, // Satellite has no capture of this system's sound yet
    NoOutput,        // the PC has nothing on to play a sound on
    NotPermitted,    // the system has not let Satellite record the sound
    CaptureFailed,   // it should work, and did not
};

constexpr MediaFault faultOf(SoundReason reason) noexcept {
    switch (reason) {
    case SoundReason::None:
        return MediaFault::None;
    case SoundReason::NotOnThisSystem:
        return MediaFault::NotSupported;
    case SoundReason::NoOutput:
    case SoundReason::NotPermitted:
    case SoundReason::CaptureFailed:
        break;
    }
    return MediaFault::BackendUnavailable;
}

constexpr const char* reasonName(SoundReason reason) noexcept {
    switch (reason) {
    case SoundReason::None:
        break;
    case SoundReason::NotOnThisSystem:
        return "notOnThisSystem";
    case SoundReason::NoOutput:
        return "noOutput";
    case SoundReason::NotPermitted:
        return "notPermitted";
    case SoundReason::CaptureFailed:
        return "captureFailed";
    }
    return "";
}

struct SoundSupport {
    SoundReason reason = SoundReason::NotOnThisSystem;
    std::string detail; // the platform's own words, for whoever reads the JSON
    int64_t code = 0;   // and its number, for the log
    // The device the PC plays on, by the name its owner sees. People name these after
    // themselves: it is for the dashboard, never for a log or the diagnostics file.
    std::string outputName;
    // Additive D-95 sound strategy metadata.
    bool virtualSinkSupported = false;
    bool virtualSinkAvailable = false;
    bool muteBreaksLoopback = false;
    SoundStrategy strategyActive = SoundStrategy::LoopbackShared;
    double periodMs = 5.0;
};

struct SoundStart {
    SoundStrategy strategy = SoundStrategy::Auto;
};

struct SoundStartResult {
    bool started = false;
    SoundReason reason = SoundReason::CaptureFailed; // why not
    std::string detail;                              // as in SoundSupport
    int64_t code = 0;
};

// Control calls only, one thread at a time.
class ISoundPort {
  public:
    virtual ~ISoundPort() = default;
    virtual SoundSupport support() = 0;
    virtual SoundStartResult start(ISoundSink& sink) = 0;
    // Strategy-aware start overload; defaults to start(sink) for existing ports/mocks.
    virtual SoundStartResult start(const SoundStart& /*what*/, ISoundSink& sink) {
        return start(sink);
    }
    // The sink is not called again once this returns. Harmless when not started.
    virtual void stop() = 0;
    // Runs on any thread whenever `support` would answer differently: an output came or
    // went. Set once, before the first call; it only signals.
    virtual void setChangeCallback(std::function<void()> changed) = 0;
};

} // namespace satellite::screen
