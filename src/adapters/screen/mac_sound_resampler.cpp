// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_sound_resampler.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace satellite::screen {

namespace {

constexpr double CUTOFF_FRACTION = 0.92;
constexpr float SURROUND_MIX_GAIN = 0.70710678F;

} // namespace

bool MacSoundResampler::configure(uint32_t inSampleRateHz, uint32_t inChannels,
                                  size_t maxInputFrames) {
    if (inSampleRateHz == 0U || inChannels == 0U || maxInputFrames == 0U) {
        stereoScratch_.clear();
        inChannels_ = 0U;
        return false;
    }

    inSampleRateHz_ = inSampleRateHz;
    inChannels_ = inChannels;

    const uint32_t divisor = std::gcd(inSampleRateHz, AUDIO_SAMPLE_RATE);
    upFactor_ = AUDIO_SAMPLE_RATE / divisor;
    downFactor_ = inSampleRateHz / divisor;
    linearFallback_ = false;
    tapsPerPhase_ = 0U;
    historyFrames_ = 0U;
    linearStep_ = 1.0;

    stereoScratch_.assign(maxInputFrames * PC_SOUND_CHANNELS, 0.0F);
    if (identityRate()) {
        taps_.clear();
        history_.clear();
        work_.clear();
        resampled_.clear();
    } else {
        if (upFactor_ <= MAX_POLYPHASE_UPSAMPLE) {
            buildFilter();
            historyFrames_ = tapsPerPhase_ - 1U;
        } else {
            linearFallback_ = true;
            linearStep_ =
                static_cast<double>(inSampleRateHz_) / static_cast<double>(AUDIO_SAMPLE_RATE);
            taps_.clear();
            historyFrames_ = 1U;
        }
        history_.assign(historyFrames_ * PC_SOUND_CHANNELS, 0.0F);
        work_.assign((historyFrames_ + maxInputFrames) * PC_SOUND_CHANNELS, 0.0F);
        const size_t maxOutFrames =
            (maxInputFrames * static_cast<size_t>(AUDIO_SAMPLE_RATE)) / inSampleRateHz_ + 4U;
        resampled_.assign(maxOutFrames * PC_SOUND_CHANNELS, 0.0F);
    }
    reset();
    return true;
}

void MacSoundResampler::reset() noexcept {
    std::fill(history_.begin(), history_.end(), 0.0F);
    phasePos_ = (identityRate() || linearFallback_)
                    ? 0
                    : static_cast<int64_t>(historyFrames_) * static_cast<int64_t>(upFactor_);
    linearPos_ = 0.0;
    blockFrames_ = 0U;
    blockStartAt_ = Clock::time_point{};
}

void MacSoundResampler::buildFilter() {
    const uint32_t l = upFactor_;
    const uint32_t m = downFactor_;
    tapsPerPhase_ =
        (m > l) ? static_cast<size_t>((BASE_TAPS_PER_PHASE * m + l - 1U) / l) : BASE_TAPS_PER_PHASE;

    const size_t totalTaps = tapsPerPhase_ * static_cast<size_t>(l);
    const double cutoff = CUTOFF_FRACTION * 0.5 / static_cast<double>(std::max(l, m));
    const double center = static_cast<double>(totalTaps - 1U) * 0.5;
    const double pi = std::numbers::pi;

    std::vector<double> proto(totalTaps, 0.0);
    for (size_t i = 0U; i < totalTaps; ++i) {
        const double x = static_cast<double>(i) - center;
        const double arg = 2.0 * pi * cutoff * x;
        const double sinc = (x == 0.0) ? (2.0 * cutoff) : (std::sin(arg) / (pi * x));
        const double ratio = static_cast<double>(i) / static_cast<double>(totalTaps - 1U);
        // Blackman window (~-58 dB stopband) suppresses resampler imaging.
        const double window =
            0.42 - 0.5 * std::cos(2.0 * pi * ratio) + 0.08 * std::cos(4.0 * pi * ratio);
        proto[i] = sinc * window * static_cast<double>(l);
    }

    taps_.assign(totalTaps, 0.0F);
    for (size_t phase = 0U; phase < l; ++phase) {
        double phaseSum = 0.0;
        for (size_t tap = 0U; tap < tapsPerPhase_; ++tap) {
            phaseSum += proto[phase + tap * static_cast<size_t>(l)];
        }
        const double norm = (phaseSum > 1e-9) ? (1.0 / phaseSum) : 1.0;
        for (size_t tap = 0U; tap < tapsPerPhase_; ++tap) {
            taps_[phase * tapsPerPhase_ + tap] =
                static_cast<float>(proto[phase + tap * static_cast<size_t>(l)] * norm);
        }
    }
}

void MacSoundResampler::downmixInterleavedToStereo(const float* in, uint32_t channels,
                                                   size_t frames, float* outStereo) noexcept {
    if (channels == 1U) {
        for (size_t i = 0U; i < frames; ++i) {
            const float s = clampUnit(in[i]);
            outStereo[2U * i] = s;
            outStereo[2U * i + 1U] = s;
        }
        return;
    }
    if (channels == 2U) {
        for (size_t i = 0U; i < frames * 2U; ++i) outStereo[i] = clampUnit(in[i]);
        return;
    }
    for (size_t i = 0U; i < frames; ++i) {
        const float* const frame = in + i * channels;
        float left = frame[0];
        float right = frame[1];
        if (channels >= 3U) {
            const float center = frame[2] * SURROUND_MIX_GAIN;
            left += center;
            right += center;
        }
        if (channels >= 6U) {
            left += frame[4] * SURROUND_MIX_GAIN;
            right += frame[5] * SURROUND_MIX_GAIN;
        }
        if (channels >= 8U) {
            left += frame[6] * SURROUND_MIX_GAIN;
            right += frame[7] * SURROUND_MIX_GAIN;
        }
        outStereo[2U * i] = clampUnit(left);
        outStereo[2U * i + 1U] = clampUnit(right);
    }
}

void MacSoundResampler::downmixPlanarToStereo(const float* const* channels, uint32_t channelCount,
                                              size_t frameOffset, size_t frames,
                                              float* outStereo) noexcept {
    if (channelCount == 1U) {
        const float* const ch0 = channels[0] + frameOffset;
        for (size_t i = 0U; i < frames; ++i) {
            const float s = clampUnit(ch0[i]);
            outStereo[2U * i] = s;
            outStereo[2U * i + 1U] = s;
        }
        return;
    }
    const float* const chL = channels[0] + frameOffset;
    const float* const chR = channels[1] + frameOffset;
    if (channelCount == 2U) {
        for (size_t i = 0U; i < frames; ++i) {
            outStereo[2U * i] = clampUnit(chL[i]);
            outStereo[2U * i + 1U] = clampUnit(chR[i]);
        }
        return;
    }
    const float* const chC = (channelCount >= 3U) ? (channels[2] + frameOffset) : nullptr;
    const float* const chLs = (channelCount >= 6U) ? (channels[4] + frameOffset) : nullptr;
    const float* const chRs = (channelCount >= 6U) ? (channels[5] + frameOffset) : nullptr;
    const float* const chBl = (channelCount >= 8U) ? (channels[6] + frameOffset) : nullptr;
    const float* const chBr = (channelCount >= 8U) ? (channels[7] + frameOffset) : nullptr;

    for (size_t i = 0U; i < frames; ++i) {
        float left = chL[i];
        float right = chR[i];
        if (chC != nullptr) {
            const float c = chC[i] * SURROUND_MIX_GAIN;
            left += c;
            right += c;
        }
        if (chLs != nullptr && chRs != nullptr) {
            left += chLs[i] * SURROUND_MIX_GAIN;
            right += chRs[i] * SURROUND_MIX_GAIN;
        }
        if (chBl != nullptr && chBr != nullptr) {
            left += chBl[i] * SURROUND_MIX_GAIN;
            right += chBr[i] * SURROUND_MIX_GAIN;
        }
        outStereo[2U * i] = clampUnit(left);
        outStereo[2U * i + 1U] = clampUnit(right);
    }
}

MacSoundResampler::Clock::duration
MacSoundResampler::durationOfInputFrames(size_t frames) const noexcept {
    if (inSampleRateHz_ == 0U) return Clock::duration::zero();
    const auto ns = static_cast<int64_t>((frames * 1'000'000'000ULL) / inSampleRateHz_);
    return std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns));
}

} // namespace satellite::screen
