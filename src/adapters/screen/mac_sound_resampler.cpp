// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/mac_sound_resampler.h"

#include "core/screen/audio_mix_matrix.h"

namespace satellite::screen {

bool MacSoundResampler::configure(uint32_t inSampleRateHz, uint32_t inChannels,
                                  size_t maxInputFrames) {
    if (inChannels == 0U || maxInputFrames == 0U ||
        !resampler_.configure(inSampleRateHz, AUDIO_SAMPLE_RATE, PC_SOUND_CHANNELS,
                              maxInputFrames)) {
        stereoScratch_.clear();
        resampled_.clear();
        inChannels_ = 0U;
        return false;
    }

    inSampleRateHz_ = inSampleRateHz;
    inChannels_ = inChannels;
    stereoScratch_.assign(maxInputFrames * PC_SOUND_CHANNELS, 0.0F);
    if (resampler_.identity()) {
        resampled_.clear();
    } else {
        resampled_.assign(resampler_.maxOutputFrames(maxInputFrames) * PC_SOUND_CHANNELS, 0.0F);
    }
    reset();
    return true;
}

void MacSoundResampler::reset() noexcept {
    resampler_.reset();
    blockFrames_ = 0U;
    blockStartAt_ = Clock::time_point{};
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
            const float center = frame[2] * VORBIS_BS775_COEFF;
            left += center;
            right += center;
        }
        if (channels >= 6U) {
            left += frame[4] * VORBIS_BS775_COEFF;
            right += frame[5] * VORBIS_BS775_COEFF;
        }
        if (channels >= 8U) {
            left += frame[6] * VORBIS_BS775_COEFF;
            right += frame[7] * VORBIS_BS775_COEFF;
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
            const float c = chC[i] * VORBIS_BS775_COEFF;
            left += c;
            right += c;
        }
        if (chLs != nullptr && chRs != nullptr) {
            left += chLs[i] * VORBIS_BS775_COEFF;
            right += chRs[i] * VORBIS_BS775_COEFF;
        }
        if (chBl != nullptr && chBr != nullptr) {
            left += chBl[i] * VORBIS_BS775_COEFF;
            right += chBr[i] * VORBIS_BS775_COEFF;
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
