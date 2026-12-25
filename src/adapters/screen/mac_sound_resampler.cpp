// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_sound_resampler.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace satellite::screen {

namespace {

constexpr float CUTOFF_FRACTION = 0.92F;
constexpr float SURROUND_MIX_GAIN = 0.70710678F;

float clampSample(float value) noexcept {
    if (value > 1.0F) return 1.0F;
    if (value < -1.0F) return -1.0F;
    return value;
}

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

    stereoScratch_.assign(maxInputFrames * PC_SOUND_CHANNELS, 0.0F);
    if (identityRate()) {
        taps_.clear();
        history_.clear();
        work_.clear();
        resampled_.clear();
    } else {
        buildFilter();
        history_.assign(HISTORY_FRAMES * PC_SOUND_CHANNELS, 0.0F);
        work_.assign((HISTORY_FRAMES + maxInputFrames) * PC_SOUND_CHANNELS, 0.0F);
        const size_t maxOutFrames =
            (maxInputFrames * static_cast<size_t>(upFactor_)) / static_cast<size_t>(downFactor_) +
            2U;
        resampled_.assign(maxOutFrames * PC_SOUND_CHANNELS, 0.0F);
    }
    reset();
    return true;
}

void MacSoundResampler::reset() noexcept {
    std::fill(history_.begin(), history_.end(), 0.0F);
    phasePos_ = identityRate() ? 0 : static_cast<int64_t>(HISTORY_FRAMES) * upFactor_;
    blockFrames_ = 0U;
    blockStartAt_ = Clock::time_point{};
}

void MacSoundResampler::buildFilter() {
    const size_t totalTaps = TAPS_PER_PHASE * static_cast<size_t>(upFactor_);
    const uint32_t wider = std::max(upFactor_, downFactor_);
    const float cutoff = CUTOFF_FRACTION * 0.5F / static_cast<float>(wider);
    const float center = static_cast<float>(totalTaps - 1U) * 0.5F;
    const float pi = std::numbers::pi_v<float>;

    std::vector<float> proto(totalTaps, 0.0F);
    for (size_t i = 0U; i < totalTaps; ++i) {
        const float x = static_cast<float>(i) - center;
        const float arg = 2.0F * pi * cutoff * x;
        const float sinc = (x == 0.0F) ? (2.0F * cutoff) : (std::sin(arg) / (pi * x));
        const float ratio = static_cast<float>(i) / static_cast<float>(totalTaps - 1U);
        // Blackman window (~-58 dB stopband) suppresses resampler imaging.
        const float window =
            0.42F - 0.5F * std::cos(2.0F * pi * ratio) + 0.08F * std::cos(4.0F * pi * ratio);
        proto[i] = sinc * window * static_cast<float>(upFactor_);
    }

    taps_.assign(totalTaps, 0.0F);
    for (size_t phase = 0U; phase < upFactor_; ++phase) {
        for (size_t tap = 0U; tap < TAPS_PER_PHASE; ++tap) {
            taps_[phase * TAPS_PER_PHASE + tap] = proto[phase + tap * upFactor_];
        }
    }
}

void MacSoundResampler::downmixInterleaved(const float* in, size_t frames,
                                           float* outStereo) const noexcept {
    if (inChannels_ == 1U) {
        for (size_t i = 0U; i < frames; ++i) {
            const float s = clampSample(in[i]);
            outStereo[2U * i] = s;
            outStereo[2U * i + 1U] = s;
        }
        return;
    }
    if (inChannels_ == 2U) {
        for (size_t i = 0U; i < frames * 2U; ++i) outStereo[i] = clampSample(in[i]);
        return;
    }
    for (size_t i = 0U; i < frames; ++i) {
        const float* const frame = in + i * inChannels_;
        float left = frame[0];
        float right = frame[1];
        if (inChannels_ >= 3U) {
            const float center = frame[2] * SURROUND_MIX_GAIN;
            left += center;
            right += center;
        }
        if (inChannels_ >= 6U) {
            left += frame[4] * SURROUND_MIX_GAIN;
            right += frame[5] * SURROUND_MIX_GAIN;
        }
        if (inChannels_ >= 8U) {
            left += frame[6] * SURROUND_MIX_GAIN;
            right += frame[7] * SURROUND_MIX_GAIN;
        }
        outStereo[2U * i] = clampSample(left);
        outStereo[2U * i + 1U] = clampSample(right);
    }
}

void MacSoundResampler::downmixPlanar(const float* const* channels, uint32_t channelCount,
                                      size_t frameOffset, size_t frames,
                                      float* outStereo) const noexcept {
    if (channelCount == 1U) {
        const float* const ch0 = channels[0] + frameOffset;
        for (size_t i = 0U; i < frames; ++i) {
            const float s = clampSample(ch0[i]);
            outStereo[2U * i] = s;
            outStereo[2U * i + 1U] = s;
        }
        return;
    }
    const float* const chL = channels[0] + frameOffset;
    const float* const chR = channels[1] + frameOffset;
    if (channelCount == 2U) {
        for (size_t i = 0U; i < frames; ++i) {
            outStereo[2U * i] = clampSample(chL[i]);
            outStereo[2U * i + 1U] = clampSample(chR[i]);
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
        outStereo[2U * i] = clampSample(left);
        outStereo[2U * i + 1U] = clampSample(right);
    }
}

MacSoundResampler::Clock::duration
MacSoundResampler::durationOfInputFrames(size_t frames) const noexcept {
    if (inSampleRateHz_ == 0U) return Clock::duration::zero();
    const auto ns = static_cast<int64_t>((frames * 1'000'000'000ULL) / inSampleRateHz_);
    return std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns));
}

} // namespace satellite::screen
