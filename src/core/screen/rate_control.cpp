// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/rate_control.h"

#include "core/screen/media_wire.h"

#include <algorithm>
#include <cmath>

namespace satellite::screen {

namespace {

constexpr uint32_t LATE_QUEUE_MIN_US = 5'000;
constexpr uint32_t LATE_FRAMES_TO_CUT = 2;
constexpr uint32_t DRAINING_DIVISOR = 4;
constexpr uint64_t CONGESTION_LASTS_US = 250'000;
constexpr uint64_t CUT_KEEPS_PERCENT = 85;
constexpr uint64_t CUT_OF_CAPACITY_PERCENT = 90;
constexpr uint32_t SLOW_SAMPLES_TO_CUT = 2;
constexpr uint64_t CLIMB_LIMIT_OF_CAPACITY_PERCENT = 60;
constexpr uint64_t CLIMB_PERCENT_PER_SECOND = 4;
constexpr uint64_t CLIMB_STEP_MAX_US = 100'000;
constexpr uint64_t US_PER_SECOND = 1'000'000;
constexpr uint64_t PERCENT = 100;

constexpr uint64_t BITS_PER_BYTE = 8;

constexpr uint64_t LOSS_SPAN_US = 125'000;
constexpr uint64_t LOSS_HIGH_PERCENT = 10;
constexpr uint64_t LOSS_PRESENT_PERCENT = 5;
constexpr uint64_t LOSS_OVERFLOW_PERCENT = 25;

constexpr uint32_t PARITY_MIN_PER_BLOCK = 2;
constexpr double PARITY_OVER_EXPECTED_LOSS = 2.0;

} // namespace

BitrateController::BitrateController(const BitrateLimits& limits) noexcept
    : limits_(limits), bitsPerSecond_(std::clamp(limits.startBps, limits.floorBps,
                                                 std::max(limits.floorBps, limits.capBps))) {}

bool BitrateController::congested(uint64_t nowUs) const noexcept {
    return congestedUs_ && nowUs - *congestedUs_ < CONGESTION_LASTS_US;
}

// Whether this frame completes the evidence for a cut.
bool BitrateController::readEvidence(const FrameEvidence& evidence, uint64_t nowUs) noexcept {
    const uint32_t lateUs = std::max(limits_.frameIntervalUs / 2, LATE_QUEUE_MIN_US);
    const uint32_t before = previous_ ? previous_->queueUs : 0;
    const uint64_t sinceUs = previous_ ? evidence.sendUs - previous_->sendUs : 0;
    previous_ = evidence;

    // Frames held up by one gap arrive together, so each waited a frame interval
    // less than the one before. A queue the rate feeds does not empty like that.
    const bool draining =
        before > evidence.queueUs && before - evidence.queueUs >= sinceUs / DRAINING_DIVISOR;
    const bool late = evidence.queueUs > lateUs;
    lateRun_ = late && !draining ? lateRun_ + 1 : 0;

    const bool rising = evidence.queueUs > lateUs / 2 && evidence.queueUs > before;
    congestedUs_ = late || rising ? std::optional(nowUs) : std::nullopt;
    return lateRun_ >= LATE_FRAMES_TO_CUT || (evidence.loss && rising);
}

void BitrateController::lowerTo(uint64_t bitsPerSecond, uint32_t roundTripUs,
                                uint64_t nowUs) noexcept {
    // The effect of a cut is not in a report before then.
    const uint64_t settleUs = uint64_t{roundTripUs} + limits_.frameIntervalUs;
    if (lastCutUs_ && nowUs - *lastCutUs_ < settleUs) return;
    lastCutUs_ = nowUs;
    bitsPerSecond_ = std::max(std::min(bitsPerSecond, bitsPerSecond_), limits_.floorBps);
    // What was lost at the rate before says nothing about this one.
    spanCount_ = 0;
    span_ = {};
    spanStartUs_ = nowUs;
}

void BitrateController::cut(std::optional<uint64_t> capacityBps, uint32_t roundTripUs,
                            uint64_t nowUs) noexcept {
    uint64_t lower = bitsPerSecond_ * CUT_KEEPS_PERCENT / PERCENT;
    if (capacityBps) lower = std::min(lower, *capacityBps * CUT_OF_CAPACITY_PERCENT / PERCENT);
    lowerTo(lower, roundTripUs, nowUs);
}

// The estimate is a percentile of older samples too, so a sample above the rate
// says that the slow moment it remembers has passed.
bool BitrateController::underMeasuredCapacity(const FrameEvidence& evidence,
                                              std::optional<uint64_t> capacityBps) noexcept {
    if (evidence.capacitySampleBps) {
        if (*evidence.capacitySampleBps < bitsPerSecond_) {
            slowRun_++;
        } else if (!evidence.capacityAtMost) {
            slowRun_ = 0;
        }
    }
    return slowRun_ >= SLOW_SAMPLES_TO_CUT && capacityBps && *capacityBps < bitsPerSecond_;
}

bool BitrateController::LossSpan::atLeast(uint64_t percent) const noexcept {
    if (expected == 0 || lost <= 0) return false;
    return static_cast<uint64_t>(lost) * PERCENT >= expected * percent;
}

// A second of it: high as a whole, and there in every eighth of the second, which
// one outage however long is not.
bool BitrateController::lossHeld() const noexcept {
    if (spanCount_ < LOSS_SPANS) return false;
    LossSpan second;
    for (const LossSpan& span : spans_) {
        if (!span.atLeast(LOSS_PRESENT_PERCENT)) return false;
        second.expected += span.expected;
        second.lost += span.lost;
    }
    return second.atLeast(LOSS_HIGH_PERCENT);
}

void BitrateController::readLossSpan(uint32_t roundTripUs, uint64_t nowUs) noexcept {
    const uint64_t lastedUs = nowUs - spanStartUs_.value_or(nowUs);
    std::move_backward(spans_.begin(), spans_.end() - 1, spans_.end());
    spans_.front() = span_;
    spanCount_ = std::min(spanCount_ + 1, LOSS_SPANS);
    const LossSpan& newest = spans_[0];
    const LossSpan& before = spans_[1];
    const uint64_t sentBps = newest.bytes * BITS_PER_BYTE * US_PER_SECOND / lastedUs;
    span_ = {};
    spanStartUs_ = nowUs;

    // Two spans that lost a quarter of flights near the full rate: what arrived is
    // what the path carries, and no completed frame is left to measure it with.
    const bool nearRate = sentBps * 2 >= bitsPerSecond_;
    if (spanCount_ >= 2 && nearRate && newest.atLeast(LOSS_OVERFLOW_PERCENT) &&
        before.atLeast(LOSS_OVERFLOW_PERCENT)) {
        const uint64_t arrived =
            newest.expected - std::min(newest.expected, static_cast<uint64_t>(newest.lost));
        const uint64_t carriedBps = bitsPerSecond_ * arrived / newest.expected;
        lowerTo(carriedBps * CUT_OF_CAPACITY_PERCENT / PERCENT, roundTripUs, nowUs);
    } else if (lossHeld()) {
        lowerTo(bitsPerSecond_ * CUT_KEEPS_PERCENT / PERCENT, roundTripUs, nowUs);
    }
}

void BitrateController::onLoss(const LossEvidence& evidence, uint32_t roundTripUs,
                               uint64_t nowUs) noexcept {
    if (!spanStartUs_) spanStartUs_ = nowUs;
    span_.expected += evidence.expected;
    span_.lost += evidence.lost;
    span_.bytes += uint64_t{evidence.expected} * evidence.datagramBytes;
    if (nowUs - *spanStartUs_ >= LOSS_SPAN_US) readLossSpan(roundTripUs, nowUs);
}

void BitrateController::climb(std::optional<uint64_t> capacityBps, uint64_t nowUs) noexcept {
    if (!capacityBps || !lastFrameUs_) return;
    const uint64_t limit =
        std::min(limits_.capBps, *capacityBps * CLIMB_LIMIT_OF_CAPACITY_PERCENT / PERCENT);
    if (bitsPerSecond_ >= limit) return;
    // A still picture sends no frames; the time it lasted proves nothing.
    const uint64_t elapsedUs = std::min(nowUs - *lastFrameUs_, CLIMB_STEP_MAX_US);
    const uint64_t step =
        bitsPerSecond_ / PERCENT * CLIMB_PERCENT_PER_SECOND * elapsedUs / US_PER_SECOND;
    bitsPerSecond_ = std::min(bitsPerSecond_ + step, limit);
}

void BitrateController::onFrame(const FrameEvidence& evidence, std::optional<uint64_t> capacityBps,
                                uint32_t roundTripUs, uint64_t nowUs) noexcept {
    // "At most" is reason enough to go down to it and none to go up.
    if (evidence.capacityAtMost && evidence.capacitySampleBps &&
        (!capacityBps || *evidence.capacitySampleBps < *capacityBps)) {
        capacityBps = evidence.capacitySampleBps;
    }
    const bool slow = underMeasuredCapacity(evidence, capacityBps);
    if (readEvidence(evidence, nowUs)) {
        cut(capacityBps, roundTripUs, nowUs);
    } else if (slow && capacityBps) {
        lowerTo(*capacityBps * CUT_OF_CAPACITY_PERCENT / PERCENT, roundTripUs, nowUs);
    } else if (!congestedUs_ && !evidence.capacityAtMost) {
        climb(capacityBps, nowUs);
    }
    lastFrameUs_ = nowUs;
}

void BitrateController::onUntimedLoss(uint32_t roundTripExcessUs,
                                      std::optional<uint64_t> capacityBps, uint32_t roundTripUs,
                                      uint64_t nowUs) noexcept {
    // A flight the path keeps up with is through within its frame interval, and its
    // last datagram's round trip holds no more than that.
    if (roundTripExcessUs <= limits_.frameIntervalUs) return;
    congestedUs_ = nowUs;
    cut(capacityBps, roundTripUs, nowUs);
}

uint32_t parityPerBlock(const ParityNeeds& needs, uint32_t blocks,
                        uint32_t smallestBlock) noexcept {
    const double expectedLoss = needs.lossRate * smallestBlock * PARITY_OVER_EXPECTED_LOSS;
    const uint32_t forRate = PARITY_MIN_PER_BLOCK + static_cast<uint32_t>(std::ceil(expectedLoss));
    const uint32_t forRun = ceilDiv(needs.longestLossRun, blocks);
    // The contract's limit, which leaves a frame of one shard its floor.
    return std::min(std::max(forRate, forRun), std::max(smallestBlock, PARITY_MIN_PER_BLOCK));
}

uint32_t parityShardsFor(const ShardPlan& plan, const ParityNeeds& needs) noexcept {
    if (!plan.valid()) return 0;
    return parityPerBlock(needs, plan.blocks, plan.dataShards / plan.blocks) * plan.blocks;
}

uint32_t frameBudgetBytes(uint64_t flightBps, uint32_t frameIntervalUs, uint32_t shardLimit,
                          const ParityNeeds& needs) noexcept {
    const uint64_t datagramBytes = MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES + shardLimit;
    const uint64_t flightBytes = flightBps * frameIntervalUs / US_PER_SECOND / BITS_PER_BYTE;
    const auto datagrams = static_cast<uint32_t>(
        std::clamp<uint64_t>(flightBytes / datagramBytes, 1, MAX_DATA_SHARDS));
    // The parity depends on the data shards it leaves room for; a few rounds settle it.
    constexpr int ROUNDS = 4;
    uint32_t data = datagrams;
    for (int round = 0; round < ROUNDS; round++) {
        const uint32_t blocks = ceilDiv(data, BLOCK_MAX_DATA_SHARDS);
        const uint32_t parity = parityPerBlock(needs, blocks, data / blocks) * blocks;
        data = std::max(datagrams > parity ? datagrams - parity : 0, ceilDiv(datagrams, 2));
    }
    return std::min(data * shardLimit, MAX_FRAME_BYTES);
}

} // namespace satellite::screen
