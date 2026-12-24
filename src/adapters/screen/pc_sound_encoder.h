// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC's sound as the lane carries it: one Opus packet for each 5 ms block,
// restricted low delay and constant bitrate.
#pragma once

#include "adapters/audio/opus_codec.h"
#include "core/screen/sound_port.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace satellite::screen {

class PcSoundEncoder {
  public:
    // One or two channels. Nothing when libopus refuses.
    static std::optional<PcSoundEncoder> create(int channels);

    // Bytes written, 0 on failure. Allocates nothing.
    size_t encode(PcSoundBlock block, std::span<uint8_t> out) noexcept;

  private:
    PcSoundEncoder(std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder, int channels)
        : encoder_(std::move(encoder)), channels_(channels) {}

    std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder_;
    int channels_;
};

} // namespace satellite::screen
