// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC's sound as the lane carries it: Opus packets at 5 ms (restricted low delay)
// for the native media lane, or at the browser's negotiated ptime (10/20/40/60 ms) for
// Cast WebRTC.
#pragma once

#include "adapters/audio/opus_codec.h"
#include "core/screen/sound_port.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

struct OpusMSEncoder;

namespace satellite::screen {

struct OpusMSEncoderDeleter {
    void operator()(::OpusMSEncoder* enc) const noexcept;
};

class PcSoundEncoder {
  public:
    static constexpr size_t MAX_PTIME_MS = 60;
    static constexpr size_t MAX_FRAME_SAMPLES = 48 * MAX_PTIME_MS;

    // 1 (mono), 2 (stereo), 6 (5.1 RFC 7845 Mapping Family 1), or 8 (7.1 Mapping Family 1).
    // `ptimeMs` is 5 for the native lane, or 10/20/40/60 for Cast. Nothing when libopus refuses.
    static std::optional<PcSoundEncoder> create(int channels, uint32_t ptimeMs = 5,
                                                bool inbandFec = false);

    // Encodes one 5 ms block. Bytes written, 0 on failure. Allocates nothing.
    size_t encode(PcSoundBlock block, std::span<uint8_t> out) noexcept;

    // Encodes `frames` interleaved stereo samples (for 5/10/20/40/60 ms packets),
    // downmixing for mono or upmixing FL/FR into surround channels if channels > 2.
    // Bytes written, 0 on failure. Allocates nothing.
    size_t encodeFrames(std::span<const float> interleavedStereo, size_t frames,
                        std::span<uint8_t> out) noexcept;

    // Encodes `frames` interleaved multi-channel samples matching `channels()` in Vorbis/RFC 7845
    // channel order (2.0: [FL,FR], 5.1: [FL,FC,FR,RL,RR,LFE], 7.1: [FL,FC,FR,SL,SR,RL,RR,LFE]).
    // Bytes written, 0 on failure. Allocates nothing.
    size_t encodeMultiChannel(std::span<const float> interleavedPcm, size_t frames,
                              std::span<uint8_t> out) noexcept;

    int channels() const noexcept { return channels_; }
    bool isMultistream() const noexcept { return msEncoder_ != nullptr; }

  private:
    PcSoundEncoder(std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder,
                   std::unique_ptr<::OpusMSEncoder, OpusMSEncoderDeleter> msEncoder, int channels,
                   std::vector<float> surroundScratch)
        : encoder_(std::move(encoder)), msEncoder_(std::move(msEncoder)), channels_(channels),
          surroundScratch_(std::move(surroundScratch)) {}

    std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder_;
    std::unique_ptr<::OpusMSEncoder, OpusMSEncoderDeleter> msEncoder_;
    int channels_;
    std::vector<float> surroundScratch_;
};

} // namespace satellite::screen
