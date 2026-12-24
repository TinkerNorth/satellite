// SPDX-License-Identifier: LGPL-3.0-or-later

// Between the sound port's thread and one stream: encodes each block and hands the
// packet to the send thread. It runs on the port's thread and takes no lock.
#pragma once

#include "adapters/screen/pc_sound_encoder.h"
#include "core/screen/picture_link.h"
#include "core/screen/sound_port.h"
#include "net/screen_lane.h"

#include <atomic>
#include <cstdint>
#include <optional>

namespace satellite::screen {

class PcSoundFeed final : public ISoundSink {
  public:
    // Both outlive the feed; the port is stopped before either goes.
    PcSoundFeed(PcSoundEncoder encoder, SoundRing& ring, PictureLink::Wake sender)
        : encoder_(std::move(encoder)), ring_(ring), sender_(sender) {}

    void onSound(PcSoundBlock block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept override;
    void onSoundFailed(int64_t code) noexcept override;

    std::optional<int64_t> failure() const noexcept;

  private:
    // Silent blocks still sent after the last sound, so its tail is not cut off.
    static constexpr uint32_t TAIL_BLOCKS = 4;

    PcSoundEncoder encoder_;
    SoundRing& ring_;
    PictureLink::Wake sender_;
    uint32_t silentBlocks_ = TAIL_BLOCKS;
    std::atomic<int64_t> failedCode_{0};
    std::atomic<bool> failed_{false};
};

} // namespace satellite::screen
