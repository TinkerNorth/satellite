// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/frame_schedule.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

std::optional<RepairOrder> FrameSchedule::onReport(const ReportMessage& report,
                                                   uint64_t packetNumber, uint64_t nowUs) noexcept {
    if (!controller_.isNews(packetNumber)) return std::nullopt;
    if (watch_.stopped(nowUs, controller_.roundTripUs())) controller_.resume();
    watch_.onReport(nowUs);
    const std::optional<RepairOrder> repair = controller_.onReport(report, packetNumber, nowUs);
    start_.onReport(controller_.ackFrame());
    pace_.onReport(report.behind, report.decode10us, nowUs);
    switch (wait_.onReport(report, nowUs)) {
    case PathWait::Turn::None:
        break;
    case PathWait::Turn::Full:
        controller_.onPathFull();
        break;
    case PathWait::Turn::Emptied:
        controller_.onPathEmptied();
        break;
    case PathWait::Turn::Widened:
        controller_.onPathWidened(wait_.carriedBps());
        break;
    case PathWait::Turn::Crowded:
        controller_.onPathCrowded(wait_.deliveredBps(), nowUs);
        break;
    case PathWait::Turn::Ours:
        controller_.onPathOurs(wait_.deliveredBps(), nowUs);
        break;
    case PathWait::Turn::Foreign:
        controller_.onPathForeign();
        break;
    }
    if (wait_.full() && wait_.carriedBps() != 0) {
        controller_.onPathCarried(wait_.carriedBps(), nowUs);
    }
    return repair;
}

void FrameSchedule::onFrameSent(const SentFlight& flight, bool changed, uint64_t orderedUs,
                                uint64_t capturedUs) noexcept {
    // A picture's first frame meets a new decoder, and so does the keyframe one asked for.
    // Any other keyframe answers a loss, and the decoder runs.
    const bool asked = flight.refFrame == 0 && controller_.keyframeAsked();
    start_.onFrameSent(flight.frame, asked || !std::exchange(anySent_, true), orderedUs);
    controller_.onFlightStarted(flight);
    wait_.onFlightSent(
        {flight.frame, flight.plan.dataShards + flight.parityShards,
         flight.plan.shardBytes + static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES),
         static_cast<uint32_t>(flight.lastPacketNumber & UINT32_MAX), flight.paceBps});
    pace_.onFrameSent(orderedUs, capturedUs);
    still_.onFrameSent({flight.frame, flight.refFrame}, changed, flight.firstSendUs);
    leftOutUs_.reset();
    nextSinceUs_.reset();
}

void FrameSchedule::onFrameLeftOut(uint64_t nowUs) noexcept {
    controller_.onFrameLeftOut(nowUs);
    leftOutUs_ = nowUs;
}

FrameSchedule::Due FrameSchedule::due(uint32_t datagramLimit, bool blocked,
                                      uint64_t nowUs) noexcept {
    const Due out = decide(datagramLimit, blocked, nowUs);
    if (out.order.kind == FrameKind::Skip) nextSinceUs_.reset();
    return out;
}

FrameSchedule::Due FrameSchedule::decide(uint32_t datagramLimit, bool blocked,
                                         uint64_t nowUs) noexcept {
    Due out;
    const auto askAt = [&](uint64_t us) {
        out.askAgainUs = std::min(out.askAgainUs.value_or(us), us);
    };
    const std::optional<uint32_t> roundTripUs = controller_.roundTripUs();
    if (watch_.stopped(nowUs, roundTripUs)) return out;
    askAt(watch_.stopsUs(roundTripUs) + 1);
    if (wait_.full()) return out;

    FrameOrder order = controller_.nextFrame(datagramLimit, nowUs);
    if (order.kind == FrameKind::Skip) {
        if (order.notBeforeUs) askAt(*order.notBeforeUs);
        return out;
    }
    const bool asked = order.kind == FrameKind::Keyframe && controller_.keyframeAsked();
    if (!asked) {
        if (pace_.behind()) return out;
        const std::optional<uint64_t> startsUs = start_.notBeforeUs();
        if (startsUs && nowUs < *startsUs) {
            askAt(*startsUs);
            return out;
        }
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
        std::optional<uint64_t> repeatUs =
            leftOutUs_ ? std::optional(*leftOutUs_ + intervalUs_ + intervalUs_ / 2)
                       : still_.repeatDueUs(controller_.ackFrame());
        // Frames that were held back are not a picture that stopped either: a new one may
        // wait, and as a repeat it would be given next to no bytes.
        if (!nextSinceUs_) nextSinceUs_ = nowUs;
        if (repeatUs) repeatUs = std::max(*repeatUs, *nextSinceUs_ + intervalUs_ / 2);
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
