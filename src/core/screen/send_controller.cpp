// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/send_controller.h"

#include <algorithm>
#include <bit>

namespace satellite::screen {

namespace {

constexpr uint64_t KEYFRAME_SPACING_US = 250'000;
constexpr uint32_t KEYFRAME_HALVINGS_MAX = 5;
constexpr uint32_t RETRY_DOUBLINGS_MAX = 8; // far past the spacing it is held to
constexpr uint32_t REPAIR_MARGIN_US = 2'000;
constexpr uint64_t LOSS_RUN_MEMORY_US = 1'000'000; // the span a report's maxLossRun covers
constexpr uint32_t LARGE_FLIGHTS_VANISHED = 3;
constexpr uint64_t PACE_OVER_PEAK_PERCENT = 125;
constexpr uint64_t PERCENT = 100;
constexpr uint64_t BITS_PER_BYTE = 8;
constexpr uint64_t US_PER_SECOND = 1'000'000;

uint32_t datagramBytesOf(const ShardPlan& plan) noexcept {
    return plan.shardBytes + static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES);
}

} // namespace

SendController::SendController(const SendLimits& limits, uint32_t lastFrame) noexcept
    : limits_(limits), pacingMode_(limits.pacingMode), bitrate_(limits.bitrate),
      lastFrame_(lastFrame), maxFrameBytes_(std::min(limits.maxFrameBytes, MAX_FRAME_BYTES)) {
    bitrate_.setPacingMode(limits.pacingMode);
    if (limits.initialUserCapBps != 0ULL) bitrate_.setUserCapBps(limits.initialUserCapBps);
}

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
    if (!limits_.parityEnabled) return 0;
    return parityShardsFor(plan, parityNeeds(nowUs));
}

uint64_t SendController::flightPaceBps(uint32_t datagrams) const noexcept {
    if (datagrams <= FIRST_BURST_DATAGRAMS) return 0;
    const std::optional<uint64_t> peak = path_.peakCapacityBps();
    if (!peak || *peak == 0) return 0;
    uint64_t pacePct = PACE_OVER_PEAK_PERCENT;
    if (pacingMode_ == PacingMode::LowestLatency) {
        pacePct = 150;
    } else if (pacingMode_ == PacingMode::Smooth) {
        pacePct = 110;
    }
    return *peak * pacePct / PERCENT;
}

uint64_t SendController::flightOffsetUs(uint64_t bytesSent, uint64_t paceBps) noexcept {
    if (paceBps == 0) return 0;
    return bytesSent * BITS_PER_BYTE * US_PER_SECOND / paceBps;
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
    FrameOrder order;
    const auto skipUntil = [](uint64_t us) {
        FrameOrder skip;
        skip.notBeforeUs = us;
        return skip;
    };
    if (nowUs < retryUs_) return skipUntil(retryUs_);
    order.frame = lastFrame_ + 1;
    order.shardLimit = std::clamp(datagramLimit, uint32_t{MEDIA_DATAGRAM_START_BYTES},
                                  uint32_t{MEDIA_DATAGRAM_MAX_BYTES}) -
                       static_cast<uint32_t>(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES);
    order.maxBytes = maxFrameBytes_;
    const uint32_t rawBudget =
        limits_.parityEnabled
            ? frameBudgetBytes(bitrate_.bitsPerSecond(), limits_.bitrate.frameIntervalUs,
                               order.shardLimit, parityNeeds(nowUs))
            : static_cast<uint32_t>(
                  std::clamp<uint64_t>(bitrate_.bitsPerSecond() * limits_.bitrate.frameIntervalUs /
                                           US_PER_SECOND / BITS_PER_BYTE,
                                       order.shardLimit, MAX_FRAME_BYTES));
    order.targetBytes = std::min(rawBudget, maxFrameBytes_);

    const bool unsure = chainBroken_ || (resuming_ && ackFrame_ != lastFrame_);
    if (!keyframeOwed_ && !keyframeAsked_ && !unsure) {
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
    const uint64_t spacedUs = lastKeyframeUs_ ? *lastKeyframeUs_ + KEYFRAME_SPACING_US : 0;
    if (nowUs >= spacedUs) {
        order.kind = FrameKind::Keyframe;
        const uint32_t halved =
            order.targetBytes >> std::min(keyframesLost() + tooLarge_, KEYFRAME_HALVINGS_MAX);
        order.targetBytes = std::max(halved, std::min(order.targetBytes, SHARD_LIMIT_START));
        return order;
    }
    // A frame the encoder made and nobody sent leaves nothing to predict from, and
    // after a time without reports nobody knows what does.
    if (keyframeOwed_ || resuming_) return skipUntil(spacedUs);
    order.kind = FrameKind::Predicted;
    order.refFrame = lastFrame_;
    return order;
}

void SendController::onFlightStarted(const SentFlight& flight) noexcept {
    records_[flight.frame % RECORDS] = {flight, std::nullopt};
    const bool chainStart = flight.refFrame + 1 != flight.frame || flight.refFrame == 0;
    lastFrame_ = flight.frame;
    judgeAnswer(false, flight.firstSendUs);
    refused_ = 0;
    tooLarge_ = 0;
    leftOut_ = 0;
    retryUs_ = 0;
    if (flight.refFrame <= ackFrame_) resuming_ = false; // a keyframe's is 0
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
    }
}

void SendController::onFrameRefused(Refused why, uint64_t nowUs) noexcept {
    keyframeOwed_ = true;
    const uint64_t wait = uint64_t{limits_.bitrate.frameIntervalUs}
                          << std::min(refused_, RETRY_DOUBLINGS_MAX);
    retryUs_ = nowUs + std::min(wait, KEYFRAME_SPACING_US);
    refused_++;
    if (why == Refused::TooLarge) tooLarge_++;
    judgeAnswer(why == Refused::Empty, nowUs);
}

void SendController::judgeAnswer(bool empty, uint64_t nowUs) noexcept {
    constexpr uint32_t JUDGED = (1U << ANSWERS_JUDGED) - 1;
    uint64_t& slot = answeredUs_[answers_ % ANSWERS_JUDGED];
    const uint64_t oldestUs = slot;
    const bool enough = answers_ >= ANSWERS_JUDGED;
    slot = nowUs;
    answers_++;
    emptyAnswers_ = ((emptyAnswers_ << 1U) | (empty ? 1U : 0U)) & JUDGED;
    // Judged as it gives nothing: one that had to warm up and gives frames now is well.
    if (!empty || !enough || nowUs - oldestUs > ENCODER_FAILS_US) return;
    if (2 * static_cast<uint32_t>(std::popcount(emptyAnswers_)) >= ANSWERS_JUDGED) {
        mostlyEmpty_ = true;
    }
}

void SendController::onFrameLeftOut(uint64_t nowUs) noexcept {
    if (leftOut_ == 0) leftOutSinceUs_ = nowUs;
    leftOut_++;
    if (leftOut_ >= REFUSED_MAX && nowUs - leftOutSinceUs_ >= ENCODER_FAILS_US) {
        leavesAllOut_ = true;
    }
}

void SendController::readLoss(const ReportMessage& report, const std::optional<LossSample>& sample,
                              uint64_t nowUs) noexcept {
    longestLossRun_ = report.maxLossRun;
    if (bitrate_.congested(nowUs)) {
        congestedUs_ = nowUs;
    } else if (sample) {
        loss_.add(sample->expected, sample->lost, nowUs);
    }
}

// How long a frame waits behind a keyframe that was sent just before it, on a path as
// fast as it was measured: the keyframe's size says nothing about the path.
uint32_t SendController::behindOwnKeyframeUs(const SentFlight& flight) noexcept {
    const Record* before = recordOf(flight.frame - 1);
    const std::optional<uint64_t> capacityBps = path_.capacityBps();
    if (before == nullptr || before->flight.refFrame != 0 || !capacityBps) return 0;
    const SentFlight& keyframe = before->flight;
    const uint64_t bits = uint64_t{keyframe.plan.dataShards + keyframe.parityShards} *
                          datagramBytesOf(keyframe.plan) * BITS_PER_BYTE;
    const uint64_t tookUs = bits * US_PER_SECOND / std::max<uint64_t>(*capacityBps, 1);
    const uint64_t sinceUs = flight.firstSendUs - keyframe.firstSendUs;
    return tookUs > sinceUs
               ? static_cast<uint32_t>(std::min<uint64_t>(tookUs - sinceUs, UINT32_MAX))
               : 0;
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
        const uint32_t datagramBytes = datagramBytesOf(flight.plan);
        const PathEstimator::FrameReading reading = path_.onFrameTiming(
            timing,
            {flight.firstSendUs, flight.plan.dataShards, datagramBytes,
             record->repairedUs.has_value(), flight.parityShards, flight.paceBps},
            nowUs);
        const uint32_t ownUs = behindOwnKeyframeUs(flight);
        const uint32_t queueUs = reading.queueUs > ownUs ? reading.queueUs - ownUs : 0;
        bitrate_.onFrame({flight.firstSendUs, queueUs, loss, reading.capacityBps,
                          reading.capacityAtMost, reading.capacityAtLeast, reading.flightUs},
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
    if (!limits_.parityEnabled) return std::nullopt;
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
        // so the gap still open once all of it has passed means it was lost too.
        if (sawAllOf(lastChainStart_, report)) chainBroken_ = true;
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

// Whether the report was written after the whole of that frame could have arrived.
bool SendController::sawAllOf(uint32_t frame, const ReportMessage& report) noexcept {
    if (report.highestFrame < frame) return false;
    const Record* record = recordOf(frame);
    if (record == nullptr) return true;
    const auto last = static_cast<uint32_t>(record->flight.lastPacketNumber & UINT32_MAX);
    return clockDifference(report.highestPacket, last) >= 0;
}

std::optional<RepairOrder> SendController::onReport(const ReportMessage& report,
                                                    uint64_t packetNumber,
                                                    uint64_t nowUs) noexcept {
    if (!isNews(packetNumber)) return std::nullopt;
    lastReport_ = packetNumber;
    const std::optional<LossSample> sample = path_.onReport(report, nowUs);
    const bool loss = sample && sample->lost > 0;
    const uint32_t timedBefore = lastTimedFrame_;
    readTimings(report, loss, nowUs);
    if (lastTimedFrame_ != timedBefore) {
        untimedPeakExcessUs_ = 0;
    } else {
        untimedPeakExcessUs_ = std::max(untimedPeakExcessUs_, path_.roundTripExcessUs());
        if (loss) {
            bitrate_.onUntimedLoss(untimedPeakExcessUs_, path_.capacityBps(),
                                   path_.roundTripUs().value_or(0), nowUs);
        }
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
    // A viewer that has half of the newest keyframe says truthfully that it needs one.
    if (sawAllOf(lastKeyframe_, report)) keyframeAsked_ = report.needKeyframe;
    return readGap(report, nowUs);
}

} // namespace satellite::screen
