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
    pace_.onReport(controller_.ackFrame(), report.behind, nowUs);
    return repair;
}

void FrameSchedule::onFrameSent(const SentFlight& flight, bool changed, uint64_t orderedUs,
                                uint64_t capturedUs) noexcept {
    controller_.onFlightStarted(flight);
    pace_.onFrameSent(orderedUs, capturedUs);
    still_.onFrameSent(flight.frame, changed, flight.refFrame == 0, flight.firstSendUs);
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
    if (order.kind == FrameKind::Predicted && !blocked) {
        const std::optional<uint64_t> repeatUs = still_.repeatDueUs(controller_.ackFrame());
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
