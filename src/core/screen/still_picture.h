// SPDX-License-Identifier: LGPL-3.0-or-later

// A still picture is a shown picture (docs/contract.md, "Quiet and silence"): a decoder
// may hold a picture until later frames arrive, so when the picture stops changing it
// is sent again until the viewer has it. Pure: time comes in with each call, as
// microseconds of the host's stream clock.
#pragma once

#include <cstdint>
#include <optional>

namespace satellite::screen {

class StillPicture {
  public:
    static constexpr uint32_t REPEATS_MAX = 16;

    explicit StillPicture(uint32_t frameIntervalUs) noexcept : frameIntervalUs_(frameIntervalUs) {}

    struct Frame {
        uint32_t number = 0;
        uint32_t refFrame = 0; // 0 for a keyframe
    };
    // `changed`: the frame shows what no frame before it did.
    void onFrameSent(const Frame& frame, bool changed, uint64_t nowUs) noexcept {
        const bool keyframe = frame.refFrame == 0;
        const bool startsChain = keyframe || frame.refFrame + 1 != frame.number;
        sentUs_ = nowUs;
        repeating_ = !changed;
        // What a decoder keeps back it keeps back again after each start of its chain.
        repeats_ = changed || startsChain ? 0 : repeats_ + 1;
        // A keyframe is for a decoder that has nothing, whatever the one before it returned.
        if (changed || keyframe) showsChange_ = frame.number;
    }

    // When the same picture is due again, unless a new one or its frame in a report
    // comes first; nothing when it is not to be sent again.
    std::optional<uint64_t> repeatDueUs(uint32_t ackFrame) const noexcept {
        if (showsChange_ == 0 || ackFrame >= showsChange_ || repeats_ >= REPEATS_MAX) {
            return std::nullopt;
        }
        // Frames a little late are not a picture that stopped: a repeat between two of
        // them would hold the second up. Once it has, the interval is the stream's.
        return sentUs_ + (repeating_ ? frameIntervalUs_ : frameIntervalUs_ + frameIntervalUs_ / 2);
    }

  private:
    uint64_t sentUs_ = 0;
    uint32_t frameIntervalUs_;
    uint32_t showsChange_ = 0; // the oldest frame that shows the picture as it is
    uint32_t repeats_ = 0;
    bool repeating_ = false;
};

} // namespace satellite::screen
