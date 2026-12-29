// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure zero-allocation RFC 7845 Vorbis channel mixing matrix for multi-stream
// audio fan-out (2.0 / 5.1 / 7.1). Preserves discrete FC and LFE beds across
// 7.1 -> 5.1 downmix and 5.1 -> 7.1 upmix without touching OS audio APIs.
#pragma once

#include <cstddef>
#include <cstdint>

namespace satellite::screen {

// ITU-R BS.775-3 center/surround downmix attenuation (-3 dB = 1/sqrt(2)).
inline constexpr float VORBIS_BS775_COEFF = 0.7071067811865475F;

// Downmix interleaved RFC 7845 Vorbis PCM (1/2/6/8 channels) to stereo [FL, FR].
void downmixVorbisToStereo(const float* inInterleaved, uint8_t inChannels, size_t frames,
                           float* outStereo) noexcept;

// Downmix RFC 7845 7.1 [FL, FC, FR, SL, SR, RL, RR, LFE] to 5.1
// [FL, FC, FR, clamp(RL + 0.7071*SL), clamp(RR + 0.7071*SR), LFE], preserving
// discrete FC and LFE without collapsing through stereo.
void downmixVorbis71To51(const float* in8, size_t frames, float* out6) noexcept;

// Upmix RFC 7845 5.1 [FL, FC, FR, RL, RR, LFE] to 7.1
// [FL, FC, FR, 0, 0, RL, RR, LFE], preserving all 6 discrete beds.
void upmixVorbis51To71(const float* in6, size_t frames, float* out8) noexcept;

// Upmix interleaved stereo [FL, FR] to RFC 7845 5.1 or 7.1 by placing FL at
// index 0 and FR at index 2 and zeroing all remaining channels.
void upmixStereoToVorbisSurround(const float* in2, uint8_t outChannels, size_t frames,
                                 float* outInterleaved) noexcept;

// Unified dispatcher covering every {1, 2, 6, 8} -> {1, 2, 6, 8} RFC 7845 pair.
// Returns false only if inputs are null or channel counts are unsupported.
bool convertVorbisChannels(const float* inInterleaved, uint8_t inChannels, uint8_t outChannels,
                           size_t frames, float* outInterleaved) noexcept;

} // namespace satellite::screen
