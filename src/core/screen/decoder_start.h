// SPDX-License-Identifier: LGPL-3.0-or-later

// A decoder that is starting can take many frames' time for its first picture, and what
// is sent meanwhile piles up behind it (docs/contract.md, "A viewer that is behind"). So
// after a few frames they come further apart, and they do not stop: a decoder may need
// more of them before it returns any. Pure: time comes in with each call, as
// microseconds of the host's stream clock.
#pragma once

#include <cstdint>
#include <optional>

namespace satellite::screen {

class DecoderStart {
  public:
    static constexpr uint32_t AS_USUAL = 8; // frames, the first of the decoder among them
    static constexpr uint64_t THEN_APART_US = 50'000;

    // `starts`: the frame is the first one of a decoder that has shown nothing.
    void onFrameSent(uint32_t frame, bool starts, uint64_t orderedUs) noexcept {
        if (starts) {
            first_ = frame;
            sent_ = 0;
        }
        sent_++;
        lastUs_ = orderedUs;
    }
    void onReport(uint32_t ackFrame) noexcept {
        if (ackFrame >= first_) first_ = 0;
    }

    // Before when no frame may be ordered; nothing while the decoder runs or has had few.
    std::optional<uint64_t> notBeforeUs() const noexcept {
        if (first_ == 0 || sent_ < AS_USUAL) return std::nullopt;
        return lastUs_ + THEN_APART_US;
    }

  private:
    uint64_t lastUs_ = 0;
    uint32_t first_ = 0; // of the decoder that is starting; 0: it runs
    uint32_t sent_ = 0;  // to it, that one included
};

} // namespace satellite::screen
