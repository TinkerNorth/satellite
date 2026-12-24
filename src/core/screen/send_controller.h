// SPDX-License-Identifier: LGPL-3.0-or-later

// The sender's brain for one stream's picture: reports in, decisions out. It says
// what the next frame is (kind, reference, size), how much parity its flight
// carries, and which fresh parity answers a reported gap. It sends nothing and
// reads no clock: time comes in with each call, as microseconds of the host's
// stream clock. docs/ARCHITECTURE.md, "Screen", gives every number's reason.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/path_estimator.h"
#include "core/screen/rate_control.h"
#include "core/screen/shard_plan.h"

#include <array>
#include <cstdint>
#include <optional>

namespace satellite::screen {

struct SendLimits {
    BitrateLimits bitrate;
    uint32_t maxFrameBytes = MAX_FRAME_BYTES;
    // How many frames back the encoder can predict from; 1 is the usual chain only.
    uint32_t maxReferenceDistance = 1;
    bool wireless = true;
};

enum class FrameKind : uint8_t {
    Skip,      // encode nothing: the flight before has not left the socket
    Predicted, // from the frame before
    Repair,    // from an older frame the viewer decoded
    Keyframe,
};

struct FrameOrder {
    FrameKind kind = FrameKind::Skip;
    uint32_t frame = 0;
    uint32_t refFrame = 0;
    // The budget of an average frame at the current rate. A keyframe's halves each
    // time the one before never arrived: a path may carry frames and not that burst.
    uint32_t targetBytes = 0;
    uint32_t maxBytes = 0; // a larger frame is not sent: see onFrameTooLarge
    uint32_t shardLimit = SHARD_LIMIT_START;
};

struct SentFlight {
    uint32_t frame = 0;
    uint32_t refFrame = 0; // 0 for a keyframe
    ShardPlan plan;
    uint32_t parityShards = 0;
    uint64_t firstSendUs = 0;
    uint64_t lastPacketNumber = 0;
};

struct ParityRun {
    uint32_t firstRow = 0;
    uint32_t count = 0;
};

// Fresh parity for one frame: rows no datagram carried before, block by block.
struct RepairOrder {
    SentFlight flight;
    std::array<ParityRun, MAX_BLOCKS> blocks{};
};

class SendController {
  public:
    // Frames a repair can still be asked for: the bytes the sender has to keep.
    static constexpr uint32_t REPAIRABLE_FRAMES = 4;

    // `lastFrame` is the last one the stream carried before this controller: frame
    // numbers go on for the life of a stream.
    explicit SendController(const SendLimits& limits, uint32_t lastFrame = 0) noexcept;

    // `datagramLimit` is the largest datagram the path is known to carry.
    FrameOrder nextFrame(uint32_t datagramLimit, uint64_t nowUs) const noexcept;
    uint32_t parityShards(const ShardPlan& plan, uint64_t nowUs) const noexcept;

    // The order's frame became this flight; the next frame waits for onFlightLeft.
    void onFlightStarted(const SentFlight& flight) noexcept;
    void onFlightLeft() noexcept { flightInSocket_ = false; }
    // The encoder returned more than `maxBytes`. Nothing was sent, so nothing may
    // predict from that frame: the next is a keyframe of at most half the size.
    void onFrameTooLarge() noexcept;
    // A viewer that comes back starts at a keyframe.
    void restart() noexcept { keyframeOwed_ = true; }

    // `packetNumber` orders the reports: one that arrives after a newer one says
    // nothing.
    std::optional<RepairOrder> onReport(const ReportMessage& report, uint64_t packetNumber,
                                        uint64_t nowUs) noexcept;

    uint64_t bitsPerSecond() const noexcept { return bitrate_.bitsPerSecond(); }
    std::optional<uint32_t> roundTripUs() const noexcept { return path_.roundTripUs(); }
    std::optional<uint64_t> capacityBps() const noexcept { return path_.capacityBps(); }
    double lossRate(uint64_t nowUs) const noexcept { return loss_.rate(nowUs); }
    bool redundantSound(uint64_t nowUs) const noexcept {
        return limits_.wireless || loss_.rate(nowUs) > 0.0;
    }
    // Several flights of datagrams above the starting size were reported and not
    // one was completed, while something small still arrives.
    bool largeDatagramsVanish() const noexcept;

  private:
    struct Record {
        SentFlight flight;
        std::optional<uint64_t> repairedUs;
    };
    // Reports name frames at most this old: over a second at 240 frames a second.
    static constexpr size_t RECORDS = 256;

    Record* recordOf(uint32_t frame) noexcept;
    ParityNeeds parityNeeds(uint64_t nowUs) const noexcept;
    void readTimings(const ReportMessage& report, bool loss, uint64_t nowUs) noexcept;
    void readLoss(const ReportMessage& report, const std::optional<LossSample>& sample,
                  uint64_t nowUs) noexcept;
    void readLargeDatagrams(const ReportMessage& report,
                            const std::optional<LossSample>& sample) noexcept;
    std::optional<RepairOrder> readGap(const ReportMessage& report, uint64_t nowUs) noexcept;
    std::optional<RepairOrder> freshParity(Record& record, const ReportMessage& report,
                                           uint64_t nowUs) noexcept;
    uint32_t keyframesLost() const noexcept;
    std::optional<uint32_t> decodedReference(uint32_t frame) const noexcept;

    SendLimits limits_;
    PathEstimator path_;
    BitrateController bitrate_;
    LossWindow loss_;
    std::array<Record, RECORDS> records_{};

    // Datagrams since the newest completed frame.
    int64_t largeExpected_ = 0;
    int64_t largeLost_ = 0;
    std::optional<uint64_t> lastReport_;
    std::optional<uint64_t> congestedUs_;
    std::optional<uint64_t> lastKeyframeUs_;
    uint32_t longestLossRun_ = 0;
    uint32_t lastFrame_ = 0;
    uint32_t lastKeyframe_ = 0;
    uint32_t lastChainStart_ = 0; // the newest keyframe or repair frame
    uint32_t lastTimedFrame_ = 0;
    uint32_t ackFrame_ = 0;
    uint32_t maxFrameBytes_;
    uint32_t largeFlightsUnfinished_ = 0;
    uint32_t largeCountedFrom_ = 0;
    uint32_t keyframesLost_ = 0; // in a row, before the newest one
    bool flightInSocket_ = false;
    bool keyframeOwed_ = true;
    bool keyframeAsked_ = false;
    bool chainBroken_ = false;
};

} // namespace satellite::screen
