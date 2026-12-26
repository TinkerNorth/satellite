// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure float audio downmixer (ITU-R BS.775 mono/stereo/quad/5.1/7.1 -> stereo),
// arbitrary sample rate -> 48 kHz polyphase FIR resampler, and 240-frame (5 ms)
// stereo block chunker. Zero heap allocations after configure(), shared across all
// OS PC sound capture adapters (CoreAudio/ScreenCaptureKit, WASAPI, PipeWire/Pulse).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace satellite::audio {

inline constexpr uint32_t PCM_OUTPUT_RATE_HZ = 48'000U;
inline constexpr size_t PCM_OUTPUT_CHANNELS = 2U;
inline constexpr size_t PCM_BLOCK_FRAMES = 240U; // 5 ms at 48 kHz, matching PcSoundBlock
inline constexpr size_t PCM_BLOCK_SAMPLES = PCM_BLOCK_FRAMES * PCM_OUTPUT_CHANNELS;

// Interleaved stereo at 48 kHz, 240 frames (5 ms), full scale at 1.0.
// Type-identical to satellite::screen::PcSoundBlock.
using StereoBlock = std::span<const float, PCM_BLOCK_SAMPLES>;

// ITU-R BS.775-3 center and surround weights (-3 dB = 1 / sqrt(2)).
inline constexpr float BS775_CENTER_GAIN = 0.7071067811865475244f;
inline constexpr float BS775_SURROUND_GAIN = 0.7071067811865475244f;
// Default LFE mix per stereo channel (-6 dB per side); set to 0.0f to drop LFE.
inline constexpr float DEFAULT_LFE_GAIN = 0.5f;

// Standard SMPTE / WAVEFORMATEXTENSIBLE / CoreAudio / PipeWire channel orders.
enum class ChannelLayout : uint8_t {
    Mono,       // 1 ch: M
    Stereo,     // 2 ch: L, R
    Quad,       // 4 ch: FL, FR, RL, RR
    Surround51, // 6 ch: FL, FR, FC, LFE, RL, RR
    Surround71, // 8 ch: FL, FR, FC, LFE, RL, RR, SL, SR
};

constexpr size_t channelCount(ChannelLayout layout) noexcept {
    switch (layout) {
    case ChannelLayout::Mono:
        return 1U;
    case ChannelLayout::Stereo:
        return 2U;
    case ChannelLayout::Quad:
        return 4U;
    case ChannelLayout::Surround51:
        return 6U;
    case ChannelLayout::Surround71:
        return 8U;
    }
    return 2U;
}

struct DownmixOptions {
    ChannelLayout layout = ChannelLayout::Stereo;
    // Gain applied to LFE into both L and R (clamped to [0, 1]).
    float lfeGain = DEFAULT_LFE_GAIN;
    // When false (default), front L/R keep unity gain (0 dB) so stereo content on a
    // 5.1/7.1 desktop device plays at full level, and output is clamped to [-1, 1].
    // When true, all weights are scaled by the worst-case sum so no input can clip.
    bool normalizePeak = false;
};

// Stateless single-frame ITU-R BS.775 downmix to clamped stereo floats (NaN/Inf -> 0).
void downmixFrame(std::span<const float> inFrame, const DownmixOptions& options, float& outLeft,
                  float& outRight) noexcept;

class PcmToStereo48k {
  public:
    static constexpr uint32_t MIN_INPUT_RATE_HZ = 8'000U;
    static constexpr uint32_t MAX_INPUT_RATE_HZ = 384'000U;

    PcmToStereo48k() = default;

    // Allocates all filter taps and scratch buffers once. Returns false if
    // `inputRateHz` is outside [MIN_INPUT_RATE_HZ, MAX_INPUT_RATE_HZ].
    bool configure(uint32_t inputRateHz, DownmixOptions options = {});

    // Clears filter history and pending output samples without allocating.
    void reset() noexcept;

    bool configured() const noexcept { return configured_; }
    bool identity() const noexcept { return mode_ == Mode::Identity; }
    uint32_t inputRateHz() const noexcept { return inputRateHz_; }
    size_t inputChannels() const noexcept { return channelCount(options_.layout); }
    size_t pendingOutputFrames() const noexcept { return pendingFrames_; }
    double groupDelayOutputFrames() const noexcept { return groupDelayFrames_; }

    // Downmixes, resamples to 48 kHz, and invokes `emit(StereoBlock)` for every
    // complete 240-frame (5 ms) stereo block produced. Never allocates. Trailing
    // samples under a full input frame are ignored. Returns blocks emitted.
    template <typename Emit> size_t process(std::span<const float> interleaved, Emit&& emit) {
        auto* callback = &emit;
        return processRaw(
            interleaved,
            [](void* ctx, StereoBlock block) { (*static_cast<decltype(callback)>(ctx))(block); },
            callback);
    }

    // If partial 48 kHz frames are buffered, zero-pads the rest of the 240-frame
    // block, emits it once, and clears pendingFrames_. Never allocates.
    template <typename Emit> size_t flushWithSilence(Emit&& emit) {
        auto* callback = &emit;
        return flushWithSilenceRaw(
            [](void* ctx, StereoBlock block) { (*static_cast<decltype(callback)>(ctx))(block); },
            callback);
    }

  private:
    enum class Mode : uint8_t {
        Identity,
        ExactPolyphase,
        InterpolatedPolyphase,
    };

    using EmitFn = void (*)(void* ctx, StereoBlock block);

    static constexpr size_t SLICE_FRAMES = 256U;

    void buildExactFilter(uint32_t l, uint32_t m);
    void buildInterpolatedFilter(uint32_t inputRateHz);
    void pushOutputFrame(float left, float right, EmitFn emit, void* ctx, size_t& emitted);
    size_t processRaw(std::span<const float> interleaved, EmitFn emit, void* ctx);
    size_t flushWithSilenceRaw(EmitFn emit, void* ctx);

    bool configured_ = false;
    Mode mode_ = Mode::Identity;
    uint32_t inputRateHz_ = PCM_OUTPUT_RATE_HZ;
    DownmixOptions options_{};

    uint32_t l_ = 1U;
    uint32_t m_ = 1U;
    size_t tapsPerPhase_ = 0U;
    size_t tablePhases_ = 0U;
    int64_t exactPos_ = 0;
    double fracPos_ = 0.0;
    double fracStep_ = 1.0;
    double groupDelayFrames_ = 0.0;

    std::vector<float> taps_;
    std::vector<float> history_;
    std::vector<float> work_;
    std::array<float, PCM_BLOCK_SAMPLES> block_{};
    size_t pendingFrames_ = 0U;
};

} // namespace satellite::audio
