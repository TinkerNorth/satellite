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
    // False for a Cast WebRTC viewer, where NACK replaces parity shards.
    bool parityEnabled = true;
    // Optional live-tunable initial cap (0 = Auto, use bitrate.capBps) and pacing mode.
    uint64_t initialUserCapBps = 0;
    PacingMode pacingMode = PacingMode::Balanced;
};

enum class FrameKind : uint8_t {
    Skip,      // encode nothing now
    Predicted, // from the frame before
    Again,     // from the frame before: the same picture once more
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
    uint32_t maxBytes = 0; // a larger frame is not sent: see onFrameRefused
    uint32_t shardLimit = SHARD_LIMIT_START;
    // Of a Skip that time alone ends; nothing when the flight before has to leave.
    std::optional<uint64_t> notBeforeUs = std::nullopt;
};

struct SentFlight {
    uint32_t frame = 0;
    uint32_t refFrame = 0; // 0 for a keyframe
    ShardPlan plan;
    uint32_t parityShards = 0;
    uint64_t firstSendUs = 0;
    uint64_t lastPacketNumber = 0;
    uint64_t paceBps = 0; // 0: left in one burst; otherwise datagrams 33+ paced at this rate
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
    // First burst of every flight leaves unpaced; datagrams beyond it pace in bursts.
    static constexpr uint32_t FIRST_BURST_DATAGRAMS = 32;
    static constexpr uint32_t PACE_BURST_DATAGRAMS = 16;
    // LIVE-SAT-5: match MAX_USO_SEGMENTS = 32 at >= 80 Mbps to halve USO kernel crossings.
    static constexpr uint32_t paceBurstDatagrams(uint64_t paceBps) noexcept {
        return paceBps >= 80'000'000ULL ? 32U : PACE_BURST_DATAGRAMS;
    }

    // `lastFrame` is the last one the stream carried before this controller: frame
    // numbers go on for the life of a stream.
    explicit SendController(const SendLimits& limits, uint32_t lastFrame = 0) noexcept;

    // `datagramLimit` is the largest datagram the path is known to carry.
    FrameOrder nextFrame(uint32_t datagramLimit, uint64_t nowUs) const noexcept;
    uint32_t parityShards(const ShardPlan& plan, uint64_t nowUs) const noexcept;
    // Pacing rate for datagrams beyond FIRST_BURST_DATAGRAMS; 0 means send in one burst.
    uint64_t flightPaceBps(uint32_t datagrams) const noexcept;
    // Microseconds from flight start until the next burst after `bytesSent` bytes left.
    static uint64_t flightOffsetUs(uint64_t bytesSent, uint64_t paceBps) noexcept;

    // The order's frame became this flight.
    void onFlightStarted(const SentFlight& flight) noexcept;
    void onPathFull() noexcept { bitrate_.onPathFull(); }
    void onPathCarried(uint64_t bitsPerSecond, uint64_t nowUs) noexcept {
        bitrate_.onPathCarried(bitsPerSecond, nowUs);
    }
    void onPathEmptied() noexcept { bitrate_.onPathEmptied(); }
    void onPathWidened(uint64_t bitsPerSecond) noexcept { bitrate_.onPathWidened(bitsPerSecond); }
    void onPathCrowded(uint64_t deliveredBps, uint64_t nowUs) noexcept {
        bitrate_.onPathCrowded(deliveredBps, nowUs);
    }
    void onPathOurs(uint64_t deliveredBps, uint64_t nowUs) noexcept {
        bitrate_.onPathOurs(deliveredBps, nowUs);
    }
    void onPathForeign() noexcept {
        path_.resetBaseline();
        bitrate_.onPathForeign();
    }
    void onAddressMoved() noexcept {
        path_.resetPath();
        bitrate_.onPathReset();
    }
    // The encoder's output cannot be sent: more than `maxBytes`, or nothing at all.
    // Nothing may predict from that frame, so the next is a keyframe, a little later
    // each time, and after one that was too large it aims at half the size.
    enum class Refused : uint8_t { TooLarge, Empty };
    void onFrameRefused(Refused why, uint64_t nowUs) noexcept;
    // So many in a row that another would be no better.
    static constexpr uint32_t REFUSED_MAX = 8;
    // An empty output now and then costs a keyframe; as many of them as frames, among so
    // many answers within so long, are a picture that never moves.
    static constexpr uint32_t ANSWERS_JUDGED = 12;
    static constexpr uint64_t ENCODER_FAILS_US = 2'000'000;
    // The encoder left the ordered frame out, and what it makes next still predicts from
    // the one before.
    void onFrameLeftOut(uint64_t nowUs) noexcept;
    bool encoderFailed() const noexcept {
        return refused_ >= REFUSED_MAX || mostlyEmpty_ || leavesAllOut_;
    }
    // A viewer that comes back starts at a keyframe.
    void restart() noexcept { keyframeOwed_ = true; }
    // An edge-triggered request (such as WebRTC RTCP PLI/FIR) asked for a fresh keyframe.
    void requestKeyframe() noexcept { keyframeAsked_ = true; }
    // Frames go on after a time without reports: the first one predicts from a frame
    // the newest report says was decoded, or is a keyframe.
    void resume() noexcept { resuming_ = true; }

    // `packetNumber` orders the reports: one that arrives after a newer one says
    // nothing.
    bool isNews(uint64_t packetNumber) const noexcept {
        return !lastReport_ || packetNumber > *lastReport_;
    }
    std::optional<RepairOrder> onReport(const ReportMessage& report, uint64_t packetNumber,
                                        uint64_t nowUs) noexcept;

    // Lock-free Fast Path 1 live update: user bitrate cap (0 = Auto) and pacing mode.
    void setUserCapBps(uint64_t userCapBps) noexcept { bitrate_.setUserCapBps(userCapBps); }
    void setPacingMode(PacingMode mode) noexcept {
        pacingMode_ = mode;
        bitrate_.setPacingMode(mode);
    }
    PacingMode pacingMode() const noexcept { return pacingMode_; }
    uint64_t capBps() const noexcept { return bitrate_.capBps(); }

    // The newest frame the viewer reported out of its decoder; 0: none.
    uint32_t ackFrame() const noexcept { return ackFrame_; }
    // The newest report says NEED_KEYFRAME and no keyframe answered it yet.
    bool keyframeAsked() const noexcept { return keyframeAsked_; }
    uint64_t bitsPerSecond() const noexcept { return bitrate_.bitsPerSecond(); }
    std::optional<uint32_t> roundTripUs() const noexcept { return path_.roundTripUs(); }
    std::optional<uint64_t> capacityBps() const noexcept { return path_.capacityBps(); }
    std::optional<uint64_t> peakCapacityBps() const noexcept { return path_.peakCapacityBps(); }
    double lossRate(uint64_t nowUs) const noexcept { return loss_.rate(nowUs); }
    bool lossMeasured(uint64_t nowUs) const noexcept { return loss_.measured(nowUs); }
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
    uint32_t behindOwnKeyframeUs(const SentFlight& flight) noexcept;
    void readTimings(const ReportMessage& report, bool loss, uint64_t nowUs) noexcept;
    void readLoss(const ReportMessage& report, const std::optional<LossSample>& sample,
                  uint64_t nowUs) noexcept;
    void readLargeDatagrams(const ReportMessage& report,
                            const std::optional<LossSample>& sample) noexcept;
    std::optional<RepairOrder> readGap(const ReportMessage& report, uint64_t nowUs) noexcept;
    std::optional<RepairOrder> freshParity(Record& record, const ReportMessage& report,
                                           uint64_t nowUs) noexcept;
    uint32_t keyframesLost() const noexcept;
    void judgeAnswer(bool empty, uint64_t nowUs) noexcept;
    bool sawAllOf(uint32_t frame, const ReportMessage& report) noexcept;
    std::optional<uint32_t> decodedReference(uint32_t frame) const noexcept;

    SendLimits limits_;
    PacingMode pacingMode_ = PacingMode::Balanced;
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
    uint32_t untimedPeakExcessUs_ = 0;
    uint32_t ackFrame_ = 0;
    uint32_t maxFrameBytes_;
    uint32_t refused_ = 0;  // encoder outputs in a row that could not be sent
    uint32_t tooLarge_ = 0; // of those, the ones that were too large
    uint64_t retryUs_ = 0;  // no order before
    std::array<uint64_t, ANSWERS_JUDGED> answeredUs_{}; // the newest answers, round and round
    uint32_t answers_ = 0;
    uint32_t emptyAnswers_ = 0; // a bit for each of the newest ones, that one's lowest
    uint32_t leftOut_ = 0;      // since a frame was sent
    uint64_t leftOutSinceUs_ = 0;
    uint32_t largeFlightsUnfinished_ = 0;
    uint32_t largeCountedFrom_ = 0;
    uint32_t keyframesLost_ = 0; // in a row, before the newest one
    bool mostlyEmpty_ = false;
    bool leavesAllOut_ = false;
    bool keyframeOwed_ = true;
    bool keyframeAsked_ = false;
    bool chainBroken_ = false;
    bool resuming_ = false;
};

} // namespace satellite::screen
