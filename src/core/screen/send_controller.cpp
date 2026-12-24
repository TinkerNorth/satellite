// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/send_controller.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint64_t KEYFRAME_SPACING_US = 250'000;
constexpr uint32_t KEYFRAME_HALVINGS_MAX = 5;
constexpr uint32_t REPAIR_MARGIN_US = 2'000;
constexpr uint64_t LOSS_RUN_MEMORY_US = 1'000'000; // the span a report's maxLossRun covers
constexpr uint32_t LARGE_FLIGHTS_VANISHED = 3;

} // namespace

SendController::SendController(const SendLimits& limits, uint32_t lastFrame) noexcept
    : limits_(limits), bitrate_(limits.bitrate), lastFrame_(lastFrame),
      maxFrameBytes_(std::min(limits.maxFrameBytes, MAX_FRAME_BYTES)) {}

SendController::Record* SendController::recordOf(uint32_t frame) noexcept {
    Record& record = records_[frame % RECORDS];
    return frame != 0 && record.flight.frame == frame ? &record : nullptr;
}

ParityNeeds SendController::parityNeeds(uint64_t nowUs) const noexcept {
    // A run measured while the path's queue overflowed is not one parity can mend.
    const bool overflowed = congestedUs_ && nowUs - *congestedUs_ < LOSS_RUN_MEMORY_US;
    return {loss_.rate(nowUs), overflowed ? 0 : longestLossRun_};
}

uint32_t SendController::parityShards(const ShardPlan& plan, uint64_t nowUs) const noexcept {
    return parityShardsFor(plan, parityNeeds(nowUs));
}

// The newest frame the viewer reported decoded that the encoder can still predict from.
std::optional<uint32_t> SendController::decodedReference(uint32_t frame) const noexcept {
    if (ackFrame_ == 0 || ackFrame_ >= frame) return std::nullopt;
    if (frame - ackFrame_ > limits_.maxReferenceDistance) return std::nullopt;
    return ackFrame_;
}

// Keyframes in a row that were sent and not reported decoded.
uint32_t SendController::keyframesLost() const noexcept {
    if (ackFrame_ >= lastKeyframe_) return 0;
    return std::min(keyframesLost_ + 1, KEYFRAME_HALVINGS_MAX);
}

FrameOrder SendController::nextFrame(uint32_t datagramLimit, uint64_t nowUs) const noexcept {
    if (flightInSocket_) return {};
    FrameOrder order;
    order.frame = lastFrame_ + 1;
    order.shardLimit = std::clamp(datagramLimit, uint32_t{MEDIA_DATAGRAM_START_BYTES},
                                  uint32_t{MEDIA_DATAGRAM_MAX_BYTES}) -
                       static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES);
    order.maxBytes = maxFrameBytes_;
    order.targetBytes =
        std::min(frameBudgetBytes(bitrate_.bitsPerSecond(), limits_.bitrate.frameIntervalUs,
                                  order.shardLimit, parityNeeds(nowUs)),
                 maxFrameBytes_);

    if (!keyframeOwed_ && !keyframeAsked_ && !chainBroken_) {
        order.kind = FrameKind::Predicted;
        order.refFrame = lastFrame_;
        return order;
    }
    if (!keyframeOwed_ && !keyframeAsked_) {
        if (const std::optional<uint32_t> reference = decodedReference(order.frame)) {
            order.kind = FrameKind::Repair;
            order.refFrame = *reference;
            return order;
        }
    }
    const bool spaced = !lastKeyframeUs_ || nowUs - *lastKeyframeUs_ >= KEYFRAME_SPACING_US;
    if (spaced) {
        order.kind = FrameKind::Keyframe;
        const uint32_t halved = order.targetBytes >> keyframesLost();
        order.targetBytes = std::max(halved, std::min(order.targetBytes, SHARD_LIMIT_START));
        return order;
    }
    // A frame the encoder made and nobody sent leaves nothing to predict from.
    if (keyframeOwed_) return {};
    order.kind = FrameKind::Predicted;
    order.refFrame = lastFrame_;
    return order;
}

void SendController::onFlightStarted(const SentFlight& flight) noexcept {
    flightInSocket_ = true;
    records_[flight.frame % RECORDS] = {flight, std::nullopt};
    const bool chainStart = flight.refFrame + 1 != flight.frame || flight.refFrame == 0;
    lastFrame_ = flight.frame;
    if (chainStart) {
        lastChainStart_ = flight.frame;
        chainBroken_ = false;
    }
    if (flight.refFrame == 0) {
        keyframesLost_ = keyframesLost();
        lastKeyframe_ = flight.frame;
        lastKeyframeUs_ = flight.firstSendUs;
        keyframeOwed_ = false;
        keyframeAsked_ = false;
        maxFrameBytes_ = std::min(limits_.maxFrameBytes, MAX_FRAME_BYTES);
    }
}

void SendController::onFrameTooLarge() noexcept {
    keyframeOwed_ = true;
    maxFrameBytes_ = std::max(maxFrameBytes_ / 2, SHARD_LIMIT_START);
}

void SendController::readLoss(const ReportMessage& report, const std::optional<LossSample>& sample,
                              uint64_t nowUs) noexcept {
    longestLossRun_ = report.maxLossRun;
    if (bitrate_.congested()) {
        congestedUs_ = nowUs;
    } else if (sample) {
        loss_.add(sample->expected, sample->lost, nowUs);
    }
}

void SendController::readTimings(const ReportMessage& report, bool loss, uint64_t nowUs) noexcept {
    // Newest first on the wire; time runs the other way.
    for (size_t i = report.timingCount; i-- > 0;) {
        const FrameTiming& timing = report.timing[i];
        if (timing.frame <= lastTimedFrame_) continue; // told by an earlier report
        const Record* record = recordOf(timing.frame);
        if (record == nullptr) continue;
        lastTimedFrame_ = timing.frame;
        const SentFlight& flight = record->flight;
        const uint32_t datagramBytes =
            flight.plan.shardBytes +
            static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES);
        const PathEstimator::FrameReading reading =
            path_.onFrameTiming(timing,
                                {flight.firstSendUs, flight.plan.dataShards, datagramBytes,
                                 record->repairedUs.has_value()},
                                nowUs);
        bitrate_.onFrame({flight.firstSendUs, reading.queueUs, loss, reading.capacityBps},
                         path_.capacityBps(), path_.roundTripUs().value_or(0), nowUs);
    }
}

void SendController::readLargeDatagrams(const ReportMessage& report,
                                        const std::optional<LossSample>& sample) noexcept {
    if (lastTimedFrame_ != largeCountedFrom_) {
        largeCountedFrom_ = lastTimedFrame_;
        largeExpected_ = 0;
        largeLost_ = 0;
    }
    if (sample) {
        largeExpected_ += sample->expected;
        largeLost_ += sample->lost;
    }
    largeFlightsUnfinished_ = 0;
    for (uint32_t frame = lastFrame_; frame > lastTimedFrame_; frame--) {
        const Record* record = recordOf(frame);
        if (record == nullptr || record->flight.plan.shardBytes <= SHARD_LIMIT_START) break;
        // By packet number: a viewer that got nothing of a frame cannot name it.
        const auto last = static_cast<uint32_t>(record->flight.lastPacketNumber & UINT32_MAX);
        if (clockDifference(report.highestPacket, last) < 0) continue;
        largeFlightsUnfinished_++;
    }
}

bool SendController::largeDatagramsVanish() const noexcept {
    const bool smallArrived = largeLost_ < largeExpected_;
    return largeFlightsUnfinished_ >= LARGE_FLIGHTS_VANISHED && smallArrived &&
           largeLost_ * 2 >= largeExpected_;
}

std::optional<RepairOrder> SendController::freshParity(Record& record, const ReportMessage& report,
                                                       uint64_t nowUs) noexcept {
    const std::optional<uint32_t> roundTrip = path_.roundTripUs();
    if (!roundTrip || *roundTrip + REPAIR_MARGIN_US > limits_.bitrate.frameIntervalUs) {
        return std::nullopt;
    }
    const SentFlight& flight = record.flight;
    if (lastFrame_ - flight.frame >= REPAIRABLE_FRAMES) return std::nullopt;
    RepairOrder order;
    order.flight = flight;
    uint32_t total = 0;
    for (uint32_t block = 0; block < flight.plan.blocks; block++) {
        const uint32_t dataShards = flight.plan.blockDataShards(block);
        // No count at all: the viewer saw nothing of the frame and needs all of it.
        uint32_t asked = report.neededCount == 0 ? dataShards : 0;
        if (block < report.neededCount) {
            asked = std::min<uint32_t>(report.needed[block], dataShards);
        }
        const uint32_t firstRow = flight.plan.flightRows(flight.parityShards, block);
        if (firstRow + asked > flight.plan.blockParityRows(block)) return std::nullopt;
        order.blocks[block] = {firstRow, asked};
        total += asked;
    }
    if (total == 0) return std::nullopt;
    record.repairedUs = nowUs;
    return order;
}

std::optional<RepairOrder> SendController::readGap(const ReportMessage& report,
                                                   uint64_t nowUs) noexcept {
    if (!report.gap) {
        chainBroken_ = false;
        return std::nullopt;
    }
    if (report.gapFrame < lastChainStart_) {
        // Already answered by a frame this report may not have seen yet.
        // Completing the new start of the chain would have dropped the older gap,
        // so a frame after it with the gap still open means it was lost too.
        if (report.highestFrame > lastChainStart_) chainBroken_ = true;
        return std::nullopt;
    }
    Record* record = recordOf(report.gapFrame);
    if (record == nullptr) {
        chainBroken_ = true;
        return std::nullopt;
    }
    if (record->repairedUs) {
        const uint64_t dueUs =
            *record->repairedUs + path_.roundTripUs().value_or(0) + REPAIR_MARGIN_US;
        if (nowUs >= dueUs) chainBroken_ = true;
        return std::nullopt;
    }
    std::optional<RepairOrder> order = freshParity(*record, report, nowUs);
    if (!order) chainBroken_ = true;
    return order;
}

std::optional<RepairOrder> SendController::onReport(const ReportMessage& report,
                                                    uint64_t packetNumber,
                                                    uint64_t nowUs) noexcept {
    if (lastReport_ && packetNumber <= *lastReport_) return std::nullopt;
    lastReport_ = packetNumber;
    const std::optional<LossSample> sample = path_.onReport(report, nowUs);
    const bool loss = sample && sample->lost > 0;
    const uint32_t timedBefore = lastTimedFrame_;
    readTimings(report, loss, nowUs);
    if (loss && lastTimedFrame_ == timedBefore) {
        bitrate_.onUntimedLoss(path_.roundTripExcessUs(), path_.capacityBps(),
                               path_.roundTripUs().value_or(0), nowUs);
    }
    readLoss(report, sample, nowUs);
    if (sample) {
        const Record* newest = recordOf(lastFrame_);
        const uint32_t shardBytes = newest != nullptr ? newest->flight.plan.shardBytes : 0;
        bitrate_.onLoss(
            {sample->expected, sample->lost,
             shardBytes + static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES)},
            path_.roundTripUs().value_or(0), nowUs);
    }
    readLargeDatagrams(report, sample);
    if (report.ackFrame <= lastFrame_) ackFrame_ = report.ackFrame;
    if (report.highestFrame >= lastKeyframe_) keyframeAsked_ = report.needKeyframe;
    return readGap(report, nowUs);
}

} // namespace satellite::screen
