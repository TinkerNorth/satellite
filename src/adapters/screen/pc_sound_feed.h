// SPDX-License-Identifier: LGPL-3.0-or-later

// Between the sound port's thread and one stream: accumulates 5 ms capture blocks into
// the target Opus packet size (5 ms for the native lane, or 10/20/40/60 ms for Cast),
// encodes without allocating, and hands the packet to the send thread with no lock.
#pragma once

#include "adapters/screen/pc_sound_encoder.h"
#include "core/screen/picture_link.h"
#include "core/screen/sound_port.h"
#include "core/screen/sound_ring.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>

namespace satellite::screen {

class PcSoundFeed final : public ISoundSink {
  public:
    // Both outlive the feed; the port is stopped before either goes.
    PcSoundFeed(PcSoundEncoder encoder, SoundRing& ring, PictureLink::Wake sender,
                uint32_t ptimeMs = 5)
        : encoder_(std::move(encoder)), ring_(ring), sender_(sender),
          blocksPerPacket_(std::clamp<uint32_t>(ptimeMs / 5U, 1U, MAX_BLOCKS_PER_PACKET)) {}

    void onSound(PcSoundBlock block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept override;
    void onSoundFailed(int64_t code) noexcept override;

    std::optional<int64_t> failure() const noexcept;

  private:
    static constexpr uint32_t MAX_BLOCKS_PER_PACKET = 12; // 60 ms at 5 ms/block
    static constexpr size_t STEREO_SAMPLES_PER_BLOCK = PC_SOUND_BLOCK_FRAMES * 2;
    // Silent blocks still sent after the last sound, so its tail is not cut off.
    static constexpr uint32_t TAIL_BLOCKS = 4;

    PcSoundEncoder encoder_;
    SoundRing& ring_;
    PictureLink::Wake sender_;
    uint32_t blocksPerPacket_ = 1;
    std::array<float, MAX_BLOCKS_PER_PACKET * STEREO_SAMPLES_PER_BLOCK> accumulated_{};
    uint32_t bufferedBlocks_ = 0;
    std::chrono::steady_clock::time_point firstCapturedAt_;
    uint32_t silentBlocks_ = TAIL_BLOCKS;
    std::atomic<int64_t> failedCode_{0};
    std::atomic<bool> failed_{false};
};

} // namespace satellite::screen
