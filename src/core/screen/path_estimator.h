// SPDX-License-Identifier: LGPL-3.0-or-later

// What the viewer's reports say about the path: round trip, loss, the queue the
// path is building, and what it carries. Every number and its reason is in
// docs/ARCHITECTURE.md, "Screen". Pure: time comes in with each call, as
// microseconds of the host's stream clock.
#pragma once

#include "core/screen/media_wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

// A 32-bit clock field against another: the signed distance modulo 2^32.
constexpr int32_t clockDifference(uint32_t later, uint32_t earlier) noexcept {
    return static_cast<int32_t>(later - earlier);
}

// The smallest value put in over the last WINDOW_US, to a bucket's precision.
class WindowedMinimum {
  public:
    static constexpr uint64_t WINDOW_US = 10'000'000;

    void add(int64_t value, uint64_t nowUs) noexcept;
    std::optional<int64_t> value(uint64_t nowUs) const noexcept;

  private:
    static constexpr size_t BUCKETS = 10;
    static constexpr uint64_t BUCKET_US = WINDOW_US / BUCKETS;
    struct Bucket {
        uint64_t slot = 0; // time / BUCKET_US + 1; 0 is empty
        int64_t minimum = 0;
    };
    std::array<Bucket, BUCKETS> buckets_{};
};

// Datagrams expected and lost over the last WINDOW_US.
class LossWindow {
  public:
    static constexpr uint64_t WINDOW_US = 2'000'000;

    void add(uint32_t expected, int32_t lost, uint64_t nowUs) noexcept;
    // 0 to 1. A reordered datagram counts as lost in one report and as found in
    // the next, so the sum over the window is what counts.
    double rate(uint64_t nowUs) const noexcept;
    // Whether any was expected in the window: without one, a rate of 0 says nothing.
    bool measured(uint64_t nowUs) const noexcept;

  private:
    static constexpr size_t BUCKETS = 8;
    static constexpr uint64_t BUCKET_US = WINDOW_US / BUCKETS;
    struct Bucket {
        uint64_t slot = 0;
        uint64_t expected = 0;
        int64_t lost = 0;
    };
    static bool isRecent(const Bucket& bucket, uint64_t nowUs) noexcept;
    std::array<Bucket, BUCKETS> buckets_{};
};

// Low percentile of the recent samples of what the path carries.
class CapacityEstimate {
  public:
    void add(uint64_t bitsPerSecond) noexcept;
    // The path carries at most this much: it can lower the estimate and never raise it.
    void addAtMost(uint64_t atMost) noexcept;
    std::optional<uint64_t> bitsPerSecond() const noexcept;
    // The largest of the recent samples, for pacing long flights without under-shooting
    // on a radio whose low percentile is lower than its bursts.
    std::optional<uint64_t> peakBitsPerSecond() const noexcept;

  private:
    static constexpr size_t SAMPLES = 16;
    static constexpr size_t PERCENTILE_DIVISOR = 4;
    std::array<uint64_t, SAMPLES> samples_{};
    size_t count_ = 0;
    size_t next_ = 0;
};

// What the host knows of a frame it sent that a timing entry is read against.
struct FlightTiming {
    uint64_t firstSendUs = 0;
    uint32_t dataShards = 0;
    uint32_t datagramBytes = 0;
    bool repaired = false;
    uint32_t parityShards = 0;
    uint64_t paceBps = 0; // 0: left in one burst; otherwise paced at this rate
};

struct LossSample {
    uint32_t expected = 0;
    int32_t lost = 0; // below 0 when datagrams counted lost before arrived after all
};

class PathEstimator {
  public:
    // Loss since the report before; nothing for the first one, which only gives
    // the counts to measure from.
    std::optional<LossSample> onReport(const ReportMessage& report, uint64_t nowUs) noexcept;
    struct FrameReading {
        uint32_t queueUs = 0;                // in front of this frame, over the baseline
        std::optional<uint64_t> capacityBps; // this frame's own sample
        bool capacityAtMost = false;         // its span stopped at the field's end
        bool capacityAtLeast = false;        // a paced flight that arrived as fast as it left
        std::optional<uint32_t> flightUs;    // time the path needs for a whole such flight
    };
    FrameReading onFrameTiming(const FrameTiming& timing, const FlightTiming& flight,
                               uint64_t nowUs) noexcept;

    // A wait that belonged to somebody else: the current delay is the new zero.
    void resetBaseline() noexcept {
        baseline_ = {};
        shortestRoundTrip_ = {};
    }
    // The viewer moved to another address: forget the old path while keeping packet counts.
    void resetPath() noexcept;

    std::optional<uint32_t> roundTripUs() const noexcept { return roundTripUs_; }
    // The newest round trip over the shortest of the last 10 s: the queue as a
    // report shows it when no frame was completed to time.
    uint32_t roundTripExcessUs() const noexcept { return roundTripExcessUs_; }
    std::optional<uint64_t> capacityBps() const noexcept { return capacity_.bitsPerSecond(); }
    std::optional<uint64_t> peakCapacityBps() const noexcept {
        return capacity_.peakBitsPerSecond();
    }

  private:
    void readRoundTrip(const ReportMessage& report, uint64_t nowUs) noexcept;

    CapacityEstimate capacity_;
    WindowedMinimum baseline_;
    WindowedMinimum shortestRoundTrip_;
    std::optional<uint32_t> roundTripUs_;
    std::optional<uint32_t> clockOffset_; // of the first timed frame; delays are relative to it
    uint32_t roundTripExcessUs_ = 0;
    uint32_t lastHighestPacket_ = 0;
    uint32_t lastReceivedPackets_ = 0;
    bool counted_ = false;
    uint32_t endFrame_ = 0;
    uint32_t endUs_ = 0;
    uint64_t tailUs_ = 0;
};

} // namespace satellite::screen
