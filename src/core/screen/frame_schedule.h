// SPDX-License-Identifier: LGPL-3.0-or-later

// Which frame of a stream's picture is due, and when to ask again: what the send
// controller would send, held back while no reports come, the viewer is behind or its
// decoder is starting, and the same picture once more while a still one has not left the viewer's
// decoder. Pure: time comes in with each call, as microseconds of the host's stream clock.
#pragma once

#include "core/screen/decoder_start.h"
#include "core/screen/path_wait.h"
#include "core/screen/report_watch.h"
#include "core/screen/send_controller.h"
#include "core/screen/still_picture.h"
#include "core/screen/viewer_pace.h"

#include <cstdint>
#include <optional>

namespace satellite::screen {

class FrameSchedule {
  public:
    // `watch` goes on: a stream that gains a picture was reporting before it.
    FrameSchedule(const SendLimits& limits, uint32_t lastFrame, const ReportWatch& watch) noexcept
        : controller_(limits, lastFrame), wait_(limits.bitrate.frameIntervalUs),
          pace_(limits.bitrate.frameIntervalUs), still_(limits.bitrate.frameIntervalUs),
          watch_(watch), intervalUs_(limits.bitrate.frameIntervalUs) {
        if (limits.initialUserCapBps != 0ULL || limits.pacingMode != PacingMode::Balanced) {
            setRateTuning(limits.initialUserCapBps, limits.pacingMode);
        }
    }

    // Lock-free Fast Path 1 live update for user bitrate cap (0 = Auto) and pacing mode.
    void setRateTuning(uint64_t userCapBps, PacingMode mode) noexcept {
        controller_.setUserCapBps(userCapBps);
        controller_.setPacingMode(mode);
        wait_.setPacingMode(mode);
        pace_.setPacingMode(mode);
        pacingMode_ = mode;
    }
    PacingMode pacingMode() const noexcept { return pacingMode_; }

    SendController& controller() noexcept { return controller_; }
    const SendController& controller() const noexcept { return controller_; }
    const PathWait& pathWait() const noexcept { return wait_; }
    const ReportWatch& watch() const noexcept { return watch_; }
    ViewerPace& pace() noexcept { return pace_; }
    const ViewerPace& pace() const noexcept { return pace_; }

    // The stream's address is proven.
    void start(uint64_t nowUs, uint32_t proofTookUs) noexcept { watch_.start(nowUs, proofTookUs); }
    // The stream's proven address moved to another path.
    void onAddressMoved() noexcept {
        controller_.onAddressMoved();
        wait_ = PathWait(intervalUs_);
        wait_.setPacingMode(pacingMode_);
    }
    std::optional<RepairOrder> onReport(const ReportMessage& report, uint64_t packetNumber,
                                        uint64_t nowUs) noexcept;
    // `changed`: it shows what no frame before it did.
    void onFrameSent(const SentFlight& flight, bool changed, uint64_t orderedUs,
                     uint64_t capturedUs) noexcept;
    // The encoder left the ordered frame out. The same one is due again: with the next
    // picture, or from the last one when none comes.
    void onFrameLeftOut(uint64_t nowUs) noexcept;

    struct Due {
        FrameOrder order; // Skip: nothing may be encoded now
        // When time alone changes the answer. Always later than `nowUs`.
        std::optional<uint64_t> askAgainUs;
    };
    // `blocked`: the PC shows a screen that cannot be captured.
    Due due(uint32_t datagramLimit, bool blocked, uint64_t nowUs) noexcept;

  private:
    Due decide(uint32_t datagramLimit, bool blocked, uint64_t nowUs) noexcept;

    SendController controller_;
    PathWait wait_;
    ViewerPace pace_;
    DecoderStart start_;
    StillPicture still_;
    ReportWatch watch_;
    uint32_t intervalUs_;
    PacingMode pacingMode_ = PacingMode::Balanced;
    std::optional<uint64_t> nextSinceUs_; // the next new picture could have been taken
    bool anySent_ = false;
    std::optional<uint64_t> leftOutUs_; // when the newest order was; nothing once a frame is sent
};

} // namespace satellite::screen
