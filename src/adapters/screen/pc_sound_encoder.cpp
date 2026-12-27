// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/pc_sound_encoder.h"

#include <opus.h>
#if __has_include(<opus_multistream.h>)
#include <opus_multistream.h>
#else
#include <opus/opus_multistream.h>
#endif

#include <algorithm>
#include <array>

namespace satellite::screen {

void OpusMSEncoderDeleter::operator()(::OpusMSEncoder* enc) const noexcept {
    if (enc != nullptr) opus_multistream_encoder_destroy(enc);
}

namespace {

// Music and speech are transparent here at 5 ms, and the packet is 80 bytes: two of
// them, with the copy that covers a loss, stay a fraction of one datagram.
constexpr int STEREO_BITS_PER_SECOND = 128'000;
constexpr int MONO_BITS_PER_SECOND = 80'000;
constexpr int SURROUND_51_BITS_PER_SECOND = 256'000;
constexpr int SURROUND_71_BITS_PER_SECOND = 320'000;
constexpr int CAST_EXPECTED_LOSS_PERCENT = 5;
constexpr int LOW_LATENCY_OPUS_COMPLEXITY = 5;

bool configure(::OpusEncoder* encoder, int channels, uint32_t ptimeMs, bool inbandFec) {
    const int bitrate = channels == 1 ? MONO_BITS_PER_SECOND : STEREO_BITS_PER_SECOND;
    if (opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate)) != OPUS_OK) return false;
    if (opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(LOW_LATENCY_OPUS_COMPLEXITY)) != OPUS_OK) {
        return false;
    }
    if (ptimeMs <= 5) { return opus_encoder_ctl(encoder, OPUS_SET_VBR(0)) == OPUS_OK; }
    if (inbandFec) {
        if (opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1)) != OPUS_OK ||
            opus_encoder_ctl(encoder, OPUS_SET_PACKET_LOSS_PERC(CAST_EXPECTED_LOSS_PERCENT)) !=
                OPUS_OK) {
            return false;
        }
    }
    return true;
}

bool configureMultistream(::OpusMSEncoder* encoder, int channels, uint32_t ptimeMs,
                          bool inbandFec) {
    const int bitrate = (channels >= 8) ? SURROUND_71_BITS_PER_SECOND : SURROUND_51_BITS_PER_SECOND;
    if (opus_multistream_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate)) != OPUS_OK) return false;
    if (opus_multistream_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(LOW_LATENCY_OPUS_COMPLEXITY)) !=
        OPUS_OK) {
        return false;
    }
    if (ptimeMs <= 5) { return opus_multistream_encoder_ctl(encoder, OPUS_SET_VBR(0)) == OPUS_OK; }
    if (inbandFec) {
        if (opus_multistream_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1)) != OPUS_OK ||
            opus_multistream_encoder_ctl(
                encoder, OPUS_SET_PACKET_LOSS_PERC(CAST_EXPECTED_LOSS_PERCENT)) != OPUS_OK) {
            return false;
        }
    }
    return true;
}

} // namespace

std::optional<PcSoundEncoder> PcSoundEncoder::create(int channels, uint32_t ptimeMs,
                                                     bool inbandFec) {
    int error = OPUS_OK;
    // Restricted low-delay disables SILK in-band FEC; Cast (>= 10 ms) uses AUDIO when FEC
    // or >= 20 ms framing is requested so music and speech keep full fidelity and FEC works.
    const int application = (ptimeMs <= 5 || (ptimeMs < 20 && !inbandFec))
                                ? OPUS_APPLICATION_RESTRICTED_LOWDELAY
                                : OPUS_APPLICATION_AUDIO;
    if (channels == 6 || channels == 8) {
        int streams = 0;
        int coupledStreams = 0;
        std::array<unsigned char, 8> mapping{};
        // RFC 7845 Mapping Family 1: 5.1 (4 streams, 2 coupled) / 7.1 (5 streams, 3 coupled).
        std::unique_ptr<::OpusMSEncoder, OpusMSEncoderDeleter> msEncoder(
            opus_multistream_surround_encoder_create(
                static_cast<opus_int32>(AUDIO_SAMPLE_RATE), channels, /*mapping_family=*/1,
                &streams, &coupledStreams, mapping.data(), application, &error));
        if (!msEncoder || error != OPUS_OK ||
            !configureMultistream(msEncoder.get(), channels, ptimeMs, inbandFec)) {
            return std::nullopt;
        }
        std::vector<float> scratch(MAX_FRAME_SAMPLES * static_cast<size_t>(channels), 0.0F);
        return PcSoundEncoder(nullptr, std::move(msEncoder), channels, std::move(scratch));
    }
    std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder(opus_encoder_create(
        static_cast<opus_int32>(AUDIO_SAMPLE_RATE), channels, application, &error));
    if (!encoder || error != OPUS_OK || !configure(encoder.get(), channels, ptimeMs, inbandFec)) {
        return std::nullopt;
    }
    return PcSoundEncoder(std::move(encoder), nullptr, channels, {});
}

size_t PcSoundEncoder::encode(PcSoundBlock block, std::span<uint8_t> out) noexcept {
    return encodeFrames(block, PC_SOUND_BLOCK_FRAMES, out);
}

size_t PcSoundEncoder::encodeFrames(std::span<const float> interleavedStereo, size_t frames,
                                    std::span<uint8_t> out) noexcept {
    if (frames == 0 || frames > MAX_FRAME_SAMPLES || interleavedStereo.size() < frames * 2) {
        return 0;
    }
    if (msEncoder_) {
        const size_t ch = static_cast<size_t>(channels_);
        if (interleavedStereo.size() >= frames * ch) {
            return encodeMultiChannel(interleavedStereo, frames, out);
        }
        // Stereo capture source feeding a 5.1/7.1 multistream encoder: place FL at index 0
        // and FR at index 2 (RFC 7845 / Vorbis [FL, FC, FR, ...]), zeroing remaining beds.
        const size_t total = frames * ch;
        if (surroundScratch_.size() < total) return 0;
        std::fill_n(surroundScratch_.begin(), total, 0.0F);
        for (size_t i = 0; i < frames; ++i) {
            surroundScratch_[i * ch + 0U] = interleavedStereo[2U * i];
            surroundScratch_[i * ch + 2U] = interleavedStereo[2U * i + 1U];
        }
        return encodeMultiChannel(std::span<const float>(surroundScratch_.data(), total), frames,
                                  out);
    }
    if (channels_ == 1) {
        std::array<float, MAX_FRAME_SAMPLES> mono;
        for (size_t i = 0; i < frames; i++) {
            mono[i] = (interleavedStereo[2 * i] + interleavedStereo[2 * i + 1]) / 2.0F;
        }
        const int bytes = opus_encode_float(encoder_.get(), mono.data(), static_cast<int>(frames),
                                            out.data(), static_cast<opus_int32>(out.size()));
        return bytes > 0 ? static_cast<size_t>(bytes) : 0;
    }
    const int bytes =
        opus_encode_float(encoder_.get(), interleavedStereo.data(), static_cast<int>(frames),
                          out.data(), static_cast<opus_int32>(out.size()));
    return bytes > 0 ? static_cast<size_t>(bytes) : 0;
}

size_t PcSoundEncoder::encodeMultiChannel(std::span<const float> interleavedPcm, size_t frames,
                                          std::span<uint8_t> out) noexcept {
    const size_t ch = static_cast<size_t>(channels_);
    if (frames == 0 || frames > MAX_FRAME_SAMPLES || ch == 0 ||
        interleavedPcm.size() < frames * ch) {
        return 0;
    }
    if (msEncoder_) {
        const int bytes = opus_multistream_encode_float(msEncoder_.get(), interleavedPcm.data(),
                                                        static_cast<int>(frames), out.data(),
                                                        static_cast<opus_int32>(out.size()));
        return bytes > 0 ? static_cast<size_t>(bytes) : 0;
    }
    if (channels_ == 2) return encodeFrames(interleavedPcm, frames, out);
    if (channels_ == 1 && encoder_) {
        const int bytes =
            opus_encode_float(encoder_.get(), interleavedPcm.data(), static_cast<int>(frames),
                              out.data(), static_cast<opus_int32>(out.size()));
        return bytes > 0 ? static_cast<size_t>(bytes) : 0;
    }
    return 0;
}

} // namespace satellite::screen
