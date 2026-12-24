// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/pc_sound_encoder.h"

#include <opus.h>

#include <array>

namespace satellite::screen {

namespace {

// Music and speech are transparent here at 5 ms, and the packet is 80 bytes: two of
// them, with the copy that covers a loss, stay a fraction of one datagram.
constexpr int STEREO_BITS_PER_SECOND = 128'000;
constexpr int MONO_BITS_PER_SECOND = 80'000;

bool configure(::OpusEncoder* encoder, int channels) {
    const int bitrate = channels == 1 ? MONO_BITS_PER_SECOND : STEREO_BITS_PER_SECOND;
    return opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate)) == OPUS_OK &&
           opus_encoder_ctl(encoder, OPUS_SET_VBR(0)) == OPUS_OK;
}

} // namespace

std::optional<PcSoundEncoder> PcSoundEncoder::create(int channels) {
    int error = OPUS_OK;
    std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder(
        opus_encoder_create(static_cast<opus_int32>(AUDIO_SAMPLE_RATE), channels,
                            OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error));
    if (!encoder || error != OPUS_OK || !configure(encoder.get(), channels)) return std::nullopt;
    return PcSoundEncoder(std::move(encoder), channels);
}

size_t PcSoundEncoder::encode(PcSoundBlock block, std::span<uint8_t> out) noexcept {
    std::array<float, PC_SOUND_BLOCK_FRAMES> mono{};
    const float* samples = block.data();
    if (channels_ == 1) {
        for (size_t i = 0; i < mono.size(); i++) mono[i] = (block[2 * i] + block[2 * i + 1]) / 2;
        samples = mono.data();
    }
    const int bytes =
        opus_encode_float(encoder_.get(), samples, static_cast<int>(PC_SOUND_BLOCK_FRAMES),
                          out.data(), static_cast<opus_int32>(out.size()));
    return bytes > 0 ? static_cast<size_t>(bytes) : 0;
}

} // namespace satellite::screen
