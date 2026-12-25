// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/frame_schedule.h"

#include <algorithm>

namespace satellite::screen {

std::optional<RepairOrder> FrameSchedule::onReport(const ReportMessage& report,
                                                   uint64_t packetNumber, uint64_t nowUs) noexcept {
    if (!controller_.isNews(packetNumber)) return std::nullopt;
    if (watch_.stopped(nowUs, controller_.roundTripUs())) controller_.resume();
    watch_.onReport(nowUs);
    const std::optional<RepairOrder> repair = controller_.onReport(report, packetNumber, nowUs);
    pace_.onReport(report.behind, report.decode10us, nowUs);
    return repair;
}

void FrameSchedule::onFrameSent(const SentFlight& flight, bool changed, uint64_t orderedUs,
                                uint64_t capturedUs) noexcept {
    controller_.onFlightStarted(flight);
    pace_.onFrameSent(orderedUs, capturedUs);
    still_.onFrameSent({flight.frame, flight.refFrame}, changed, flight.firstSendUs);
    leftOutUs_.reset();
}

void FrameSchedule::onFrameLeftOut(uint64_t nowUs) noexcept {
    controller_.onFrameLeftOut(nowUs);
    leftOutUs_ = nowUs;
}

FrameSchedule::Due FrameSchedule::due(uint32_t datagramLimit, bool blocked,
                                      uint64_t nowUs) noexcept {
    Due out;
    const auto askAt = [&](uint64_t us) {
        out.askAgainUs = std::min(out.askAgainUs.value_or(us), us);
    };
    const std::optional<uint32_t> roundTripUs = controller_.roundTripUs();
    if (watch_.stopped(nowUs, roundTripUs)) return out;
    askAt(watch_.stopsUs(roundTripUs) + 1);

    FrameOrder order = controller_.nextFrame(datagramLimit, nowUs);
    if (order.kind == FrameKind::Skip) {
        if (order.notBeforeUs) askAt(*order.notBeforeUs);
        return out;
    }
    const bool asked = order.kind == FrameKind::Keyframe && controller_.keyframeAsked();
    if (!asked) {
        if (pace_.behind()) return out;
        const std::optional<uint64_t> notBeforeUs = pace_.notBeforeUs(nowUs);
        if (notBeforeUs && nowUs < *notBeforeUs) {
            askAt(*notBeforeUs);
            return out;
        }
    }
    // What is made at once would be asked for as fast as it is left out.
    if (order.kind != FrameKind::Predicted && leftOutUs_ && nowUs < *leftOutUs_ + intervalUs_) {
        askAt(*leftOutUs_ + intervalUs_);
        return out;
    }
    if (order.kind == FrameKind::Predicted && !blocked) {
        // Half an interval more than the next picture takes, as for a still one.
        const std::optional<uint64_t> repeatUs =
            leftOutUs_ ? std::optional(*leftOutUs_ + intervalUs_ + intervalUs_ / 2)
                       : still_.repeatDueUs(controller_.ackFrame());
        if (repeatUs && nowUs >= *repeatUs) {
            order.kind = FrameKind::Again;
        } else if (repeatUs) {
            askAt(*repeatUs);
        }
    }
    out.order = order;
    return out;
}

} // namespace satellite::screen
