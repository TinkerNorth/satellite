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
constexpr uint64_t CUT_KEEPS_PERCENT = 85;
constexpr uint64_t CUT_OF_CAPACITY_PERCENT = 90;
constexpr uint64_t CLIMB_LIMIT_OF_CAPACITY_PERCENT = 60;
constexpr uint64_t CLIMB_PERCENT_PER_SECOND = 4;
constexpr uint64_t CLIMB_STEP_MAX_US = 100'000;
constexpr uint64_t US_PER_SECOND = 1'000'000;
constexpr uint64_t PERCENT = 100;

constexpr uint32_t PARITY_MIN_PER_BLOCK = 2;
constexpr double PARITY_OVER_EXPECTED_LOSS = 2.0;

} // namespace

BitrateController::BitrateController(const BitrateLimits& limits) noexcept
    : limits_(limits), bitsPerSecond_(std::clamp(limits.startBps, limits.floorBps,
                                                 std::max(limits.floorBps, limits.capBps))) {}

// Whether this frame completes the evidence for a cut.
bool BitrateController::readEvidence(const FrameEvidence& evidence) noexcept {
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
    congested_ = late || rising;
    return lateRun_ >= LATE_FRAMES_TO_CUT || (evidence.loss && rising);
}

void BitrateController::cut(std::optional<uint64_t> capacityBps, uint32_t roundTripUs,
                            uint64_t nowUs) noexcept {
    // The effect of a cut is not in a report before then.
    const uint64_t settleUs = uint64_t{roundTripUs} + limits_.frameIntervalUs;
    if (lastCutUs_ && nowUs - *lastCutUs_ < settleUs) return;
    lastCutUs_ = nowUs;
    uint64_t lower = bitsPerSecond_ * CUT_KEEPS_PERCENT / PERCENT;
    if (capacityBps) lower = std::min(lower, *capacityBps * CUT_OF_CAPACITY_PERCENT / PERCENT);
    bitsPerSecond_ = std::max(lower, limits_.floorBps);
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
    if (readEvidence(evidence)) {
        cut(capacityBps, roundTripUs, nowUs);
    } else if (!congested_) {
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
    congested_ = true;
    cut(capacityBps, roundTripUs, nowUs);
}

uint32_t parityPerBlock(const ParityNeeds& needs, uint32_t blocks,
                        uint32_t smallestBlock) noexcept {
    const double expectedLoss = needs.lossRate * smallestBlock * PARITY_OVER_EXPECTED_LOSS;
    const uint32_t forRate = PARITY_MIN_PER_BLOCK + static_cast<uint32_t>(std::ceil(expectedLoss));
    const uint32_t forRun = ceilDiv(needs.longestLossRun, blocks);
    return std::min(std::max(forRate, forRun), smallestBlock);
}

uint32_t parityShardsFor(const ShardPlan& plan, const ParityNeeds& needs) noexcept {
    if (!plan.valid()) return 0;
    return parityPerBlock(needs, plan.blocks, plan.dataShards / plan.blocks) * plan.blocks;
}

uint32_t frameBudgetBytes(uint64_t flightBps, uint32_t frameIntervalUs, uint32_t shardLimit,
                          const ParityNeeds& needs) noexcept {
    constexpr uint64_t BITS_PER_BYTE = 8;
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
