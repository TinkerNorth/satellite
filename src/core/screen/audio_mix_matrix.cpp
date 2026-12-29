// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/audio_mix_matrix.h"

#include <algorithm>
#include <cstring>

namespace satellite::screen {

namespace {

constexpr float clampUnit(float v) noexcept { return std::clamp(v, -1.0F, 1.0F); }

} // namespace

void downmixVorbisToStereo(const float* inInterleaved, uint8_t inChannels, size_t frames,
                           float* outStereo) noexcept {
    if (inInterleaved == nullptr || outStereo == nullptr || frames == 0U) return;
    if (inChannels == 1U) {
        for (size_t f = 0U; f < frames; ++f) {
            const float s = clampUnit(inInterleaved[f]);
            outStereo[f * 2U] = s;
            outStereo[f * 2U + 1U] = s;
        }
        return;
    }
    if (inChannels == 2U) {
        std::memcpy(outStereo, inInterleaved, frames * 2U * sizeof(float));
        return;
    }
    if (inChannels == 6U) {
        // RFC 7845 5.1 Vorbis order: [0:FL, 1:FC, 2:FR, 3:RL, 4:RR, 5:LFE]
        for (size_t f = 0U; f < frames; ++f) {
            const float* src = inInterleaved + f * 6U;
            const float c = src[1] * VORBIS_BS775_COEFF;
            outStereo[f * 2U] = clampUnit(src[0] + c + src[3] * VORBIS_BS775_COEFF);
            outStereo[f * 2U + 1U] = clampUnit(src[2] + c + src[4] * VORBIS_BS775_COEFF);
        }
        return;
    }
    if (inChannels == 8U) {
        // RFC 7845 7.1 Vorbis order: [0:FL, 1:FC, 2:FR, 3:SL, 4:SR, 5:RL, 6:RR, 7:LFE]
        for (size_t f = 0U; f < frames; ++f) {
            const float* src = inInterleaved + f * 8U;
            const float c = src[1] * VORBIS_BS775_COEFF;
            outStereo[f * 2U] = clampUnit(src[0] + c + (src[3] + src[5]) * VORBIS_BS775_COEFF);
            outStereo[f * 2U + 1U] = clampUnit(src[2] + c + (src[4] + src[6]) * VORBIS_BS775_COEFF);
        }
        return;
    }
    for (size_t f = 0U; f < frames; ++f) {
        outStereo[f * 2U] = clampUnit(inInterleaved[f * inChannels]);
        outStereo[f * 2U + 1U] = clampUnit(inInterleaved[f * inChannels + 1U]);
    }
}

void downmixVorbis71To51(const float* in8, size_t frames, float* out6) noexcept {
    if (in8 == nullptr || out6 == nullptr || frames == 0U) return;
    // RFC 7845 7.1: [0:FL, 1:FC, 2:FR, 3:SL, 4:SR, 5:RL, 6:RR, 7:LFE]
    // RFC 7845 5.1: [0:FL, 1:FC, 2:FR, 3:RL, 4:RR, 5:LFE]
    for (size_t f = 0U; f < frames; ++f) {
        const float* src = in8 + f * 8U;
        float* dst = out6 + f * 6U;
        dst[0] = clampUnit(src[0]);
        dst[1] = clampUnit(src[1]);
        dst[2] = clampUnit(src[2]);
        dst[3] = clampUnit(src[5] + src[3] * VORBIS_BS775_COEFF);
        dst[4] = clampUnit(src[6] + src[4] * VORBIS_BS775_COEFF);
        dst[5] = clampUnit(src[7]);
    }
}

void upmixVorbis51To71(const float* in6, size_t frames, float* out8) noexcept {
    if (in6 == nullptr || out8 == nullptr || frames == 0U) return;
    // RFC 7845 5.1: [0:FL, 1:FC, 2:FR, 3:RL, 4:RR, 5:LFE]
    // RFC 7845 7.1: [0:FL, 1:FC, 2:FR, 3:SL=0, 4:SR=0, 5:RL, 6:RR, 7:LFE]
    for (size_t f = 0U; f < frames; ++f) {
        const float* src = in6 + f * 6U;
        float* dst = out8 + f * 8U;
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 0.0F;
        dst[4] = 0.0F;
        dst[5] = src[3];
        dst[6] = src[4];
        dst[7] = src[5];
    }
}

void upmixStereoToVorbisSurround(const float* in2, uint8_t outChannels, size_t frames,
                                 float* outInterleaved) noexcept {
    if (in2 == nullptr || outInterleaved == nullptr || frames == 0U) return;
    if (outChannels == 2U) {
        std::memcpy(outInterleaved, in2, frames * 2U * sizeof(float));
        return;
    }
    if (outChannels != 6U && outChannels != 8U) return;
    std::memset(outInterleaved, 0, frames * outChannels * sizeof(float));
    for (size_t f = 0U; f < frames; ++f) {
        const float* src = in2 + f * 2U;
        float* dst = outInterleaved + f * outChannels;
        // RFC 7845 5.1 & 7.1 both place FL at index 0 and FR at index 2.
        dst[0] = src[0];
        dst[2] = src[1];
    }
}

bool convertVorbisChannels(const float* inInterleaved, uint8_t inChannels, uint8_t outChannels,
                           size_t frames, float* outInterleaved) noexcept {
    if (inInterleaved == nullptr || outInterleaved == nullptr) return false;
    if (frames == 0U) return true;
    const auto supported = [](uint8_t ch) noexcept {
        return ch == 1U || ch == 2U || ch == 6U || ch == 8U;
    };
    if (!supported(inChannels) || !supported(outChannels)) return false;

    if (inChannels == outChannels) {
        if (inInterleaved != outInterleaved) {
            std::memcpy(outInterleaved, inInterleaved, frames * outChannels * sizeof(float));
        }
        return true;
    }
    if (outChannels == 2U) {
        downmixVorbisToStereo(inInterleaved, inChannels, frames, outInterleaved);
        return true;
    }
    if (outChannels == 1U) {
        for (size_t f = 0U; f < frames; ++f) {
            float stereo[2]{0.0F, 0.0F};
            downmixVorbisToStereo(inInterleaved + f * inChannels, inChannels, 1U, stereo);
            outInterleaved[f] = clampUnit(0.5F * (stereo[0] + stereo[1]));
        }
        return true;
    }
    if (inChannels == 8U && outChannels == 6U) {
        downmixVorbis71To51(inInterleaved, frames, outInterleaved);
        return true;
    }
    if (inChannels == 6U && outChannels == 8U) {
        upmixVorbis51To71(inInterleaved, frames, outInterleaved);
        return true;
    }
    if (inChannels == 2U && (outChannels == 6U || outChannels == 8U)) {
        upmixStereoToVorbisSurround(inInterleaved, outChannels, frames, outInterleaved);
        return true;
    }
    if (inChannels == 1U && (outChannels == 6U || outChannels == 8U)) {
        std::memset(outInterleaved, 0, frames * outChannels * sizeof(float));
        for (size_t f = 0U; f < frames; ++f) {
            const float s = clampUnit(inInterleaved[f]);
            float* dst = outInterleaved + f * outChannels;
            dst[0] = s;
            dst[2] = s;
        }
        return true;
    }
    return false;
}

} // namespace satellite::screen
