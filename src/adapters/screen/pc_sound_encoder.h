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

namespace satellite::screen {

class PcSoundEncoder {
  public:
    static constexpr size_t MAX_PTIME_MS = 60;
    static constexpr size_t MAX_FRAME_SAMPLES = 48 * MAX_PTIME_MS;

    // One or two channels. `ptimeMs` is 5 for the native lane, or 10/20/40/60 for Cast.
    // Nothing when libopus refuses.
    static std::optional<PcSoundEncoder> create(int channels, uint32_t ptimeMs = 5,
                                                bool inbandFec = false);

    // Encodes one 5 ms block. Bytes written, 0 on failure. Allocates nothing.
    size_t encode(PcSoundBlock block, std::span<uint8_t> out) noexcept;

    // Encodes `frames` interleaved stereo samples (for 5/10/20/40/60 ms packets).
    // Bytes written, 0 on failure. Allocates nothing.
    size_t encodeFrames(std::span<const float> interleavedStereo, size_t frames,
                        std::span<uint8_t> out) noexcept;

  private:
    PcSoundEncoder(std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder, int channels)
        : encoder_(std::move(encoder)), channels_(channels) {}

    std::unique_ptr<::OpusEncoder, audio::OpusEncoderDeleter> encoder_;
    int channels_;
};

} // namespace satellite::screen
