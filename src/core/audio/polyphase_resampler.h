// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure multi-channel float32 polyphase windowed-sinc audio resampler
// (4-term Blackman-Harris, ~-92 dB stopband). Supports exact rational rate
// ratios (up to 1024 phases) and linearly interpolated 256-phase polyphase
// branches for arbitrary prime/drift rates, across 1..8 interleaved channels
// (specialized fast paths for 1, 2, 6, and 8 channels). Allocates only in
// configure(); process() and reset() are noexcept, lock-free, and zero-alloc.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace satellite::audio {

inline constexpr uint32_t RESAMPLER_MIN_RATE_HZ = 8'000U;
inline constexpr uint32_t RESAMPLER_MAX_RATE_HZ = 384'000U;
inline constexpr size_t RESAMPLER_MAX_CHANNELS = 8U;

class PolyphaseResampler {
  public:
    PolyphaseResampler() = default;

    // Allocates filter taps and slice scratch once. Returns false and marks
    // unconfigured if rates are outside [8000, 384000] Hz, channels outside
    // [1, 8], or maxSliceFrames == 0.
    bool configure(uint32_t inRateHz, uint32_t outRateHz, size_t channels,
                   size_t maxSliceFrames = 960U);

    // Resets filter history and phase state without allocating.
    void reset() noexcept;

    bool configured() const noexcept { return configured_; }
    bool identity() const noexcept { return mode_ == Mode::Identity; }
    bool interpolated() const noexcept { return mode_ == Mode::InterpolatedPolyphase; }
    uint32_t inRateHz() const noexcept { return inRateHz_; }
    uint32_t outRateHz() const noexcept { return outRateHz_; }
    size_t channels() const noexcept { return channels_; }
    size_t tapsPerPhase() const noexcept { return tapsPerPhase_; }
    size_t maxSliceFrames() const noexcept { return maxSliceFrames_; }
    bool historyAllZero() const noexcept { return historyAllZero_; }
    double groupDelayOutputFrames() const noexcept { return groupDelayFrames_; }
    double groupDelayUs() const noexcept { return groupDelayUs_; }

    // Strict upper bound on frames process() can produce for `inFrames`.
    size_t maxOutputFrames(size_t inFrames) const noexcept;

    // Resamples `inFrames` interleaved frames from `inPcm` into `outPcm`
    // (capacity `outCapFrames * channels()`). Callers should supply
    // `outCapFrames >= maxOutputFrames(inFrames)` to avoid dropping truncated
    // slice tails; smaller capacities remain memory-safe and clamp internal
    // phase cursors to valid history floors. When `inputAllZero` is true,
    // `inPcm` may be nullptr and exact-zero history skips FIR convolution.
    // When `clampUnitOutput` is true, non-finite outputs become 0 and values
    // are clamped to [-1, 1]. Returns output frames written. Never allocates.
    size_t process(const float* inPcm, size_t inFrames, float* outPcm, size_t outCapFrames,
                   bool inputAllZero = false, bool clampUnitOutput = false) noexcept;

  private:
    enum class Mode : uint8_t {
        Identity,
        ExactPolyphase,
        InterpolatedPolyphase,
    };

    void buildFilter(uint32_t l, uint32_t m);
    size_t processSlice(const float* inPcm, size_t sliceFrames, float* outPcm, size_t outCapFrames,
                        bool inputAllZero, bool clampUnitOutput) noexcept;

    bool configured_ = false;
    Mode mode_ = Mode::Identity;
    uint32_t inRateHz_ = 48'000U;
    uint32_t outRateHz_ = 48'000U;
    size_t channels_ = 2U;
    size_t maxSliceFrames_ = 0U;

    uint32_t l_ = 1U;
    uint32_t m_ = 1U;
    size_t tapsPerPhase_ = 0U;
    size_t tablePhases_ = 0U;
    int64_t exactPos_ = 0;
    double fracPos_ = 0.0;
    double fracStep_ = 1.0;
    double groupDelayFrames_ = 0.0;
    double groupDelayUs_ = 0.0;
    bool historyAllZero_ = true;

    std::vector<float> taps_;
    std::vector<float> history_;
    std::vector<float> work_;
};

} // namespace satellite::audio
