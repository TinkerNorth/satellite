// SPDX-License-Identifier: LGPL-3.0-or-later

// Exact-rational sample-rate conversion for controller audio (int16 PCM),
// backed by the shared Blackman-Harris PolyphaseResampler.
//
// Why this exists: the wire rate is pinned at AUDIO_SAMPLE_RATE_HZ (48 kHz),
// while an emulated DualShock 4 v2 USB-audio persona runs 32 kHz speaker out /
// 16 kHz mic in. Allocates only in configure(); steady-state process() chunks
// perform zero heap allocations when the caller reserves `out`.
#pragma once

#include "core/audio/polyphase_resampler.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace satellite {
namespace audio {

class RationalResampler {
  public:
    RationalResampler() = default;

    // (Re)configure and drop all history. Rates outside [8000, 384000] Hz,
    // equal rates, or unsupported channel counts configure the identity so a
    // caller never has to special-case a bad probe.
    void configure(int inRateHz, int outRateHz, int channels) {
        channels_ = channels >= 1 ? channels : 1;
        inFloat_.clear();
        outFloat_.clear();
        if (inRateHz <= 0 || outRateHz <= 0 || inRateHz == outRateHz ||
            !resampler_.configure(static_cast<uint32_t>(inRateHz), static_cast<uint32_t>(outRateHz),
                                  static_cast<size_t>(channels_), SLICE_FRAMES)) {
            identity_ = true;
            resampler_ = {};
            return;
        }
        identity_ = resampler_.identity();
        if (!identity_) {
            const auto ch = static_cast<size_t>(channels_);
            inFloat_.assign(SLICE_FRAMES * ch, 0.0F);
            outFloat_.assign(resampler_.maxOutputFrames(SLICE_FRAMES) * ch, 0.0F);
        }
    }

    bool identity() const noexcept { return identity_; }
    int channels() const noexcept { return channels_; }

    // Forget filter history without re-deriving coefficients (e.g. replug).
    void clear() noexcept {
        if (!identity_) resampler_.reset();
    }

    // Largest output frame count process() can append for `inFrames`.
    size_t maxOutputFrames(size_t inFrames) const noexcept {
        return identity_ ? inFrames : resampler_.maxOutputFrames(inFrames);
    }

    // Convert `frames` interleaved int16 frames and APPEND to `out`.
    void process(const int16_t* in, size_t frames, std::vector<int16_t>& out) {
        const auto ch = static_cast<size_t>(channels_);
        if (frames == 0U || in == nullptr) return;
        if (identity_) {
            out.insert(out.end(), in, in + frames * ch);
            return;
        }

        out.reserve(out.size() + maxOutputFrames(frames) * ch);
        const size_t outCapFrames = outFloat_.size() / ch;
        size_t offset = 0U;
        while (offset < frames) {
            const size_t slice = std::min(SLICE_FRAMES, frames - offset);
            const size_t inSamples = slice * ch;
            const int16_t* const src = in + offset * ch;
            for (size_t i = 0U; i < inSamples; ++i) inFloat_[i] = static_cast<float>(src[i]);
            const size_t produced =
                resampler_.process(inFloat_.data(), slice, outFloat_.data(), outCapFrames);
            const size_t outSamples = produced * ch;
            for (size_t i = 0U; i < outSamples; ++i) out.push_back(clampToI16(outFloat_[i]));
            offset += slice;
        }
    }

  private:
    static constexpr size_t SLICE_FRAMES = 1920U; // 40 ms at 48 kHz

    static int16_t clampToI16(float v) noexcept {
        const float r = v >= 0.0F ? v + 0.5F : v - 0.5F;
        if (r > 32767.0F) return 32767;
        if (r < -32768.0F) return -32768;
        return static_cast<int16_t>(r);
    }

    int channels_ = 1;
    bool identity_ = true;
    PolyphaseResampler resampler_{};
    std::vector<float> inFloat_;
    std::vector<float> outFloat_;
};

} // namespace audio
} // namespace satellite
