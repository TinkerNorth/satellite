// SPDX-License-Identifier: LGPL-3.0-or-later

// How much a stream sends: the bitrate of its flights and the parity in them.
// The numbers and their reasons are in docs/ARCHITECTURE.md, "Screen".
#pragma once

#include "core/screen/shard_plan.h"
#include "core/screen/stream_params.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

struct BitrateLimits {
    uint32_t frameIntervalUs = 0;
    uint64_t startBps = 0;
    uint64_t floorBps = 0;
    uint64_t capBps = 0;
};

// One completed frame as the path delivered it.
struct FrameEvidence {
    uint64_t sendUs = 0;
    uint32_t queueUs = 0;
    bool loss = false; // the report that timed this frame counted lost datagrams
    // What this one frame measured of the path, if it could.
    std::optional<uint64_t> capacitySampleBps = std::nullopt;
    bool capacityAtMost = false;                     // the path carries that much or less
    bool capacityAtLeast = false;                    // paced in bursts: arrived as fast as it left
    std::optional<uint32_t> flightUs = std::nullopt; // time the path needs for a whole flight
};

// What one report counted since the one before it.
struct LossEvidence {
    uint32_t expected = 0;
    int32_t lost = 0;
    uint32_t datagramBytes = 0; // of the picture's datagrams, which are most of them
};

// The rate counts whole flights (data, parity and headers), because that is what
// the path carries and what the capacity is measured in.
class BitrateController {
  public:
    explicit BitrateController(const BitrateLimits& limits) noexcept;

    void onFrame(const FrameEvidence& evidence, std::optional<uint64_t> capacityBps,
                 uint32_t roundTripUs, uint64_t nowUs) noexcept;

    // A report that counted losses and timed no frame, with the round trip this much
    // over its shortest: a path so far behind that nothing is completed.
    void onUntimedLoss(uint32_t roundTripExcessUs, std::optional<uint64_t> capacityBps,
                       uint32_t roundTripUs, uint64_t nowUs) noexcept;

    // Loss as a witness of its own: a path whose buffer is shorter than a frame
    // interval drops what it cannot carry before any delay shows.
    void onLoss(const LossEvidence& evidence, uint32_t roundTripUs, uint64_t nowUs) noexcept;

    // Decisions from PathWait (docs/ARCHITECTURE.md, "Screen").
    void onPathFull() noexcept;
    void onPathCarried(uint64_t bitsPerSecond, uint64_t nowUs) noexcept;
    void onPathEmptied() noexcept { behind_ = false; }
    void onPathWidened(uint64_t bitsPerSecond) noexcept;
    void onPathCrowded(uint64_t deliveredBps, uint64_t nowUs) noexcept;
    void onPathOurs(uint64_t deliveredBps, uint64_t nowUs) noexcept;
    void onPathForeign() noexcept;
    void onPathReset() noexcept;

    uint64_t bitsPerSecond() const noexcept { return bitsPerSecond_; }
    uint64_t capBps() const noexcept { return limits_.capBps; }
    // Lock-free Fast Path 1 live update: 0 clears back to the stream's Auto cap.
    void setUserCapBps(uint64_t userCapBps) noexcept;
    void setPacingMode(PacingMode mode) noexcept { pacingMode_ = mode; }
    PacingMode pacingMode() const noexcept { return pacingMode_; }
    // Whether the path showed a queue a moment ago: loss that comes with one is the
    // path's queue overflowing, which parity cannot repair. It ends by itself, because
    // the frame that would show the queue gone may need the parity to complete.
    bool congested(uint64_t nowUs) const noexcept;

  private:
    bool readEvidence(const FrameEvidence& evidence, uint64_t nowUs) noexcept;
    // One stretch of reports: long enough that chance does not decide its loss.
    struct LossSpan {
        uint64_t expected = 0;
        int64_t lost = 0;
        uint64_t bytes = 0;
        bool atLeast(uint64_t percent) const noexcept;
    };
    static constexpr size_t LOSS_SPANS = 8;

    bool underMeasuredCapacity(const FrameEvidence& evidence,
                               std::optional<uint64_t> capacityBps) noexcept;
    void readLossSpan(uint32_t roundTripUs, uint64_t nowUs) noexcept;
    bool lossHeld() const noexcept;
    void cut(std::optional<uint64_t> capacityBps, uint32_t roundTripUs, uint64_t nowUs) noexcept;
    void lowerTo(uint64_t bitsPerSecond, uint32_t roundTripUs, uint64_t nowUs) noexcept;
    void climb(std::optional<uint64_t> capacityBps, uint64_t nowUs) noexcept;
    void climbByFlight(uint32_t flightUs, std::optional<uint64_t> frameCapacityBps,
                       uint64_t nowUs) noexcept;
    uint64_t climbCap(uint64_t nowUs) const noexcept;
    uint64_t climbLimitOfCapacityPercent() const noexcept;

    BitrateLimits limits_;
    uint64_t defaultCapBps_;
    PacingMode pacingMode_ = PacingMode::Balanced;
    uint64_t bitsPerSecond_;
    uint64_t beforeHoldBps_ = 0;
    uint64_t beforeCutBps_ = 0; // before cuts the rate has not returned from yet
    uint64_t ceilingBps_ = 0;   // of a crowded radio
    uint64_t ceilingUntilUs_ = 0;
    uint64_t ceilingLastsUs_ = 0;
    std::array<uint64_t, 2> heldSamples_{};
    uint32_t heldSampleCount_ = 0;
    bool behind_ = false;
    std::optional<FrameEvidence> previous_;
    std::optional<uint64_t> lastCutUs_;
    std::optional<uint64_t> lastFrameUs_;
    std::optional<uint64_t> spanStartUs_;
    LossSpan span_;
    std::array<LossSpan, LOSS_SPANS> spans_{}; // newest first, since the last cut
    size_t spanCount_ = 0;
    uint32_t lateRun_ = 0;
    uint32_t slowRun_ = 0;
    std::optional<uint64_t> congestedUs_; // when the newest sign of a queue was read
};

struct ParityNeeds {
    double lossRate = 0.0;
    uint32_t longestLossRun = 0;
};

// Parity shards for each block of the next flight.
uint32_t parityPerBlock(const ParityNeeds& needs, uint32_t blocks, uint32_t smallestBlock) noexcept;
uint32_t parityShardsFor(const ShardPlan& plan, const ParityNeeds& needs) noexcept;

// The encoded bytes a frame may have for its flight to keep to `flightBps`.
uint32_t frameBudgetBytes(uint64_t flightBps, uint32_t frameIntervalUs, uint32_t shardLimit,
                          const ParityNeeds& needs) noexcept;

} // namespace satellite::screen
