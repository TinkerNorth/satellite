// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/path_estimator.h"

#include "core/bits.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr int32_t ROUND_TRIP_MAX_US = 5'000'000;
constexpr int64_t ROUND_TRIP_SMOOTHING = 8;
constexpr uint32_t CAPACITY_MIN_DATAGRAMS = 8;
constexpr int64_t IDLE_GAP_MIN_US = 2'000;
constexpr uint64_t PACED_AT_LEAST_PERCENT = 90;
constexpr uint64_t PERCENT = 100;
constexpr uint64_t BITS_PER_BYTE_US = 8'000'000; // bytes per microsecond to bits per second

uint32_t low32(uint64_t us) noexcept { return static_cast<uint32_t>(us & UINT32_MAX); }

} // namespace

void WindowedMinimum::add(int64_t value, uint64_t nowUs) noexcept {
    const uint64_t slot = nowUs / BUCKET_US + 1;
    Bucket& bucket = buckets_[slot % BUCKETS];
    if (bucket.slot != slot) {
        bucket = {slot, value};
    } else {
        bucket.minimum = std::min(bucket.minimum, value);
    }
}

std::optional<int64_t> WindowedMinimum::value(uint64_t nowUs) const noexcept {
    const uint64_t newest = nowUs / BUCKET_US + 1;
    std::optional<int64_t> smallest;
    for (const Bucket& bucket : buckets_) {
        if (bucket.slot == 0 || bucket.slot + BUCKETS <= newest) continue;
        smallest = smallest ? std::min(*smallest, bucket.minimum) : bucket.minimum;
    }
    return smallest;
}

void LossWindow::add(uint32_t expected, int32_t lost, uint64_t nowUs) noexcept {
    const uint64_t slot = nowUs / BUCKET_US + 1;
    Bucket& bucket = buckets_[slot % BUCKETS];
    if (bucket.slot != slot) bucket = {slot, 0, 0};
    bucket.expected += expected;
    bucket.lost += lost;
}

bool LossWindow::isRecent(const Bucket& bucket, uint64_t nowUs) noexcept {
    return bucket.slot != 0 && bucket.slot + BUCKETS > nowUs / BUCKET_US + 1;
}

bool LossWindow::measured(uint64_t nowUs) const noexcept {
    return std::any_of(buckets_.begin(), buckets_.end(), [nowUs](const Bucket& bucket) {
        return isRecent(bucket, nowUs) && bucket.expected != 0;
    });
}

double LossWindow::rate(uint64_t nowUs) const noexcept {
    uint64_t expected = 0;
    int64_t lost = 0;
    for (const Bucket& bucket : buckets_) {
        if (!isRecent(bucket, nowUs)) continue;
        expected += bucket.expected;
        lost += bucket.lost;
    }
    if (expected == 0 || lost <= 0) return 0.0;
    return std::min(1.0, static_cast<double>(lost) / static_cast<double>(expected));
}

void CapacityEstimate::add(uint64_t bitsPerSecond) noexcept {
    samples_[next_] = bitsPerSecond;
    next_ = (next_ + 1) % SAMPLES;
    count_ = std::min(count_ + 1, SAMPLES);
}

void CapacityEstimate::addAtMost(uint64_t atMost) noexcept {
    const std::optional<uint64_t> now = bitsPerSecond();
    if (now && atMost < *now) add(atMost);
}

std::optional<uint64_t> CapacityEstimate::bitsPerSecond() const noexcept {
    if (count_ == 0) return std::nullopt;
    std::array<uint64_t, SAMPLES> sorted = samples_;
    const auto end = sorted.begin() + static_cast<std::ptrdiff_t>(count_);
    const auto low =
        sorted.begin() + static_cast<std::ptrdiff_t>((count_ - 1) / PERCENTILE_DIVISOR);
    std::nth_element(sorted.begin(), low, end);
    return *low;
}

std::optional<uint64_t> CapacityEstimate::peakBitsPerSecond() const noexcept {
    if (count_ == 0) return std::nullopt;
    const auto end = samples_.begin() + static_cast<std::ptrdiff_t>(count_);
    return *std::max_element(samples_.begin(), end);
}

void PathEstimator::resetPath() noexcept {
    capacity_ = {};
    baseline_ = {};
    shortestRoundTrip_ = {};
    roundTripUs_.reset();
    clockOffset_.reset();
    roundTripExcessUs_ = 0;
    endFrame_ = 0;
    endUs_ = 0;
    tailUs_ = 0;
}

void PathEstimator::readRoundTrip(const ReportMessage& report, uint64_t nowUs) noexcept {
    // A saturated hold says only "at least this long", or that nothing was there to echo.
    if (report.receivedPackets == 0 || report.holdUs == REPORT_FIELD_SATURATED) return;
    const int32_t sample =
        clockDifference(low32(nowUs), report.echoSendTimeUs + uint32_t{report.holdUs});
    if (sample < 0 || sample > ROUND_TRIP_MAX_US) return;
    shortestRoundTrip_.add(sample, nowUs);
    roundTripExcessUs_ =
        static_cast<uint32_t>(sample - shortestRoundTrip_.value(nowUs).value_or(sample));
    if (!roundTripUs_) {
        roundTripUs_ = static_cast<uint32_t>(sample);
        return;
    }
    const int64_t smoothed = *roundTripUs_;
    roundTripUs_ =
        static_cast<uint32_t>(smoothed + (int64_t{sample} - smoothed) / ROUND_TRIP_SMOOTHING);
}

std::optional<LossSample> PathEstimator::onReport(const ReportMessage& report,
                                                  uint64_t nowUs) noexcept {
    readRoundTrip(report, nowUs);
    const uint32_t expected = report.highestPacket - lastHighestPacket_;
    const uint32_t received = report.receivedPackets - lastReceivedPackets_;
    lastHighestPacket_ = report.highestPacket;
    lastReceivedPackets_ = report.receivedPackets;
    if (!counted_) {
        counted_ = true;
        return std::nullopt;
    }
    // Reports are read in order, so neither count can go back; one that says so
    // is a viewer that miscounts, and it measures nothing.
    if (clockDifference(expected, 0) < 0 || clockDifference(received, 0) < 0) return std::nullopt;
    return LossSample{expected, clockDifference(expected, received)};
}

PathEstimator::FrameReading PathEstimator::onFrameTiming(const FrameTiming& timing,
                                                         const FlightTiming& flight,
                                                         uint64_t nowUs) noexcept {
    FrameReading out;
    const uint32_t offset = timing.firstArrivalUs - low32(flight.firstSendUs);
    if (!clockOffset_) clockOffset_ = offset;
    const int64_t delay = clockDifference(offset, *clockOffset_);
    // A frame that arrived after the previous one's parity had long gone did not wait
    // behind our own datagrams: its delay is the new zero.
    if (endFrame_ != 0 && timing.frame == endFrame_ + 1) {
        const int64_t gap = clockDifference(timing.firstArrivalUs, endUs_);
        if (gap > static_cast<int64_t>(tailUs_ * 2) + IDLE_GAP_MIN_US) baseline_ = {};
    }
    endFrame_ = timing.spanUs == REPORT_FIELD_SATURATED ? 0 : timing.frame;
    endUs_ = timing.firstArrivalUs + timing.spanUs;
    tailUs_ = timing.packets > 1
                  ? uint64_t{timing.spanUs} * flight.parityShards / (timing.packets - 1U)
                  : 0;
    baseline_.add(delay, nowUs);

    // Until a frame is complete it took at most its data shards to complete it;
    // parity that arrived later is in `packets` but not in the span. A repaired
    // frame's span holds a round trip.
    const uint32_t datagrams = std::min<uint32_t>(timing.packets, flight.dataShards);
    if (datagrams >= CAPACITY_MIN_DATAGRAMS && timing.spanUs != 0 && !flight.repaired) {
        const uint64_t bytes = uint64_t{datagrams - 1} * flight.datagramBytes;
        const uint64_t rawBps = bytes * BITS_PER_BYTE_US / timing.spanUs;
        out.capacityAtMost = timing.spanUs == REPORT_FIELD_SATURATED;
        out.capacityAtLeast = !out.capacityAtMost && flight.paceBps != 0 &&
                              rawBps * PERCENT >= flight.paceBps * PACED_AT_LEAST_PERCENT;
        if (out.capacityAtMost) {
            out.capacityBps = rawBps;
            capacity_.addAtMost(rawBps);
        } else if (out.capacityAtLeast) {
            out.capacityBps = std::min(rawBps, flight.paceBps);
            capacity_.add(*out.capacityBps);
        } else {
            out.capacityBps = rawBps;
            capacity_.add(rawBps);
        }
    }
    if (timing.packets >= 2 && !flight.repaired && timing.spanUs != REPORT_FIELD_SATURATED &&
        !out.capacityAtLeast) {
        const uint64_t wholeUs = uint64_t{timing.spanUs} *
                                 (flight.dataShards + flight.parityShards) / (timing.packets - 1U);
        out.flightUs = static_cast<uint32_t>(std::min<uint64_t>(wholeUs, UINT32_MAX));
    }
    const int64_t queue = delay - baseline_.value(nowUs).value_or(delay);
    out.queueUs = static_cast<uint32_t>(std::max<int64_t>(queue, 0));
    return out;
}

} // namespace satellite::screen
