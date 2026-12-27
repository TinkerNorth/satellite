// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/path_wait.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint64_t FULL_MIN_US = 25'000;
constexpr uint64_t FULL_MAX_US = 2'000'000;
constexpr uint64_t SLOW_FLIGHT_PERCENT = 90; // of a frame interval
constexpr uint64_t PACED_AT_LEAST_PERCENT = 90;
constexpr uint64_t CROWDED_INTERVALS = 6;
constexpr uint64_t CROWDED_MIN_US = 100'000;
constexpr uint64_t CROWDED_FLIGHT_PERCENT = 110;
constexpr uint64_t EASING_US = 250'000;
constexpr uint32_t PATIENCE_MAX = 3;
constexpr uint64_t PATIENCE_LASTS_US = 10'000'000;
constexpr uint16_t FLIGHT_MIN_PACKETS = 4;
constexpr uint64_t PERCENT = 100;
constexpr uint64_t BITS_PER_BYTE_US = 8'000'000; // bytes per microsecond to bits per second

} // namespace

PathWait::PathWait(uint32_t frameIntervalUs) noexcept
    : intervalUs_(std::max<uint32_t>(frameIntervalUs, 1)),
      fullAboveUs_(std::max(2 * intervalUs_, FULL_MIN_US)) {}

void PathWait::setPacingMode(PacingMode mode) noexcept {
    pacingMode_ = mode;
    switch (mode) {
    case PacingMode::LowestLatency:
        fullAboveUs_ = std::max(intervalUs_ + intervalUs_ / 2, uint64_t{15'000});
        break;
    case PacingMode::Balanced:
        fullAboveUs_ = std::max(2 * intervalUs_, FULL_MIN_US);
        break;
    case PacingMode::Smooth:
        fullAboveUs_ = std::max(3 * intervalUs_, uint64_t{40'000});
        break;
    }
}

void PathWait::onFlightSent(const PathFlight& flight) noexcept {
    const uint64_t before = newest_ != 0 ? newest().bytesThrough : 0;
    newest_++;
    sent_[newest_ % FLIGHTS] = {flight, before + uint64_t{flight.datagrams} * flight.datagramBytes};
}

bool PathWait::allArrived(const ReportMessage& report) const noexcept {
    if (newest_ == 0) return true;
    const PathFlight& last = newest().flight;
    // The newest frame can be timed while its parity is on the way, or lost.
    if (report.timingCount > 0 && report.timing[0].frame == last.frame) return true;
    return clockDifference(report.highestPacket, last.lastPacket) >= 0;
}

// The picture's bytes in the packets up to that one. Sound and IDLE have numbers of their
// own between the flights and next to no bytes, so they are counted as none.
std::optional<uint64_t> PathWait::bytesThrough(uint32_t packet) const noexcept {
    for (uint32_t back = 0; back < FLIGHTS && back < newest_; back++) {
        const Sent& at = sent_[(newest_ - back) % FLIGHTS];
        if (clockDifference(packet, at.flight.lastPacket) >= 0) return at.bytesThrough;
        const uint32_t missing = at.flight.lastPacket - packet;
        if (missing < at.flight.datagrams) {
            return at.bytesThrough - uint64_t{missing} * at.flight.datagramBytes;
        }
    }
    // Before the first flight, nothing of the picture had been sent yet.
    return newest_ < FLIGHTS ? std::optional<uint64_t>(0) : std::nullopt;
}

uint64_t PathWait::flightUsAt(uint64_t bitsPerSecond) const noexcept {
    if (newest_ == 0) return 0;
    const PathFlight& last = newest().flight;
    return uint64_t{last.datagrams} * last.datagramBytes * BITS_PER_BYTE_US /
           std::max<uint64_t>(bitsPerSecond, 1);
}

void PathWait::begin(const ReportMessage& report) noexcept {
    firstLateUs_ = lateUs_;
    fromArrivalUs_ = report.echoArrivalUs;
    fromReceived_ = report.receivedPackets;
    fromPacket_ = report.highestPacket;
    quickestUs_.reset();
    quickestBps_ = 0;
    deliveredBps_ = 0;
    pacedArrival_ = false;
}

// What arrived since the wait began. While it lasts the path is never idle, so that is
// what it carries of this stream.
void PathWait::readDelivered(const ReportMessage& report) noexcept {
    const int32_t tookUs = clockDifference(report.echoArrivalUs, fromArrivalUs_);
    const int32_t passed = clockDifference(report.highestPacket, fromPacket_);
    const int32_t received = clockDifference(report.receivedPackets, fromReceived_);
    if (tookUs < 0 || static_cast<uint64_t>(tookUs) < intervalUs_ / 2) return;
    if (passed <= 0 || received < 2) return;
    const std::optional<uint64_t> from = bytesThrough(fromPacket_);
    const std::optional<uint64_t> to = bytesThrough(report.highestPacket);
    if (!from || !to || *to <= *from) return;
    const uint64_t arrived = (*to - *from) * static_cast<uint32_t>(std::min(received, passed)) /
                             static_cast<uint32_t>(passed);
    deliveredBps_ = arrived * BITS_PER_BYTE_US / static_cast<uint32_t>(tookUs);
}

void PathWait::readFlights(const ReportMessage& report) noexcept {
    for (uint32_t i = 0; i < report.timingCount; i++) {
        const FrameTiming& timing = report.timing[i];
        if (clockDifference(timing.firstArrivalUs + timing.spanUs, fromArrivalUs_) < 0) continue;
        // Two or three timed packets are dominated by a short tail shard or a single receive
        // batch; require at least four before trusting one flight's span over deliveredBps_.
        if (timing.packets < FLIGHT_MIN_PACKETS) continue;
        for (uint32_t back = 0; back < FLIGHTS && back < newest_; back++) {
            const PathFlight& flight = sent_[(newest_ - back) % FLIGHTS].flight;
            if (flight.frame != timing.frame) continue;
            const uint64_t spanUs = std::max<uint32_t>(timing.spanUs, 1);
            const uint32_t gaps = timing.packets - 1U;
            const uint64_t wholeUs = spanUs * flight.datagrams / gaps;
            const uint64_t bps = uint64_t{gaps} * flight.datagramBytes * BITS_PER_BYTE_US / spanUs;
            // A paced flight arrives no faster than it left: when it kept up with its own
            // pace it says "at least this much" and must not count as a slow path.
            const bool paceLimited =
                flight.paceBps != 0 && bps * PERCENT >= flight.paceBps * PACED_AT_LEAST_PERCENT;
            if (paceLimited) {
                pacedArrival_ = true;
                if (wholeUs >= intervalUs_ / 2) break;
            }
            if (!quickestUs_ || wholeUs < *quickestUs_) {
                quickestUs_ = wholeUs;
                quickestBps_ = paceLimited ? std::min(bps, flight.paceBps) : bps;
            }
            break;
        }
    }
}

PathWait::Turn PathWait::onReport(const ReportMessage& report, uint64_t nowUs) noexcept {
    const bool nothingToEcho = report.holdUs == REPORT_FIELD_SATURATED && report.echoArrivalUs == 0;
    if (report.receivedPackets == 0 || nothingToEcho) return Turn::None;
    const uint32_t offset = report.echoArrivalUs - report.echoSendTimeUs;
    if (!clockOffset_) clockOffset_ = offset;
    delayUs_ = clockDifference(offset, *clockOffset_);
    shortest_.add(delayUs_, nowUs);
    lateUs_ = static_cast<uint64_t>(
        std::max<int64_t>(delayUs_ - shortest_.value(nowUs).value_or(delayUs_), 0));

    if (lateUs_ <= intervalUs_) {
        firstLateUs_.reset();
        if (state_ == State::Full) readFlights(report);
    } else {
        if (!firstLateUs_) begin(report);
        readDelivered(report);
        readFlights(report);
    }
    const bool all = allArrived(report);
    switch (state_) {
    case State::Full:
        return whileFull(all, nowUs);
    case State::Easing:
        return whileEasing(nowUs);
    case State::Watching:
        break;
    }
    return all && lateUs_ <= CROWDED_MIN_US ? Turn::None : watch(all, nowUs);
}

PathWait::Turn PathWait::watch(bool all, uint64_t nowUs) noexcept {
    if (!firstLateUs_) return Turn::None;
    if (patience_ != 0 && nowUs > patientSinceUs_ && nowUs - patientSinceUs_ > PATIENCE_LASTS_US) {
        patience_ = 0;
    }

    // Rule A first: when individual flights already arrive slower than the frame interval,
    // hold frames immediately rather than entering Crowded/Easing (which keeps sending and
    // can falsely declare Foreign when the rate is already at the floor).
    if (!all && lateUs_ > fullAboveUs_ && !pacedArrival_) {
        // One that stands still was there before the stream, or came with another route.
        const bool grew =
            *firstLateUs_ <= fullAboveUs_ || lateUs_ > *firstLateUs_ + intervalUs_ / 4;
        const uint64_t flightUs = quickestUs_          ? *quickestUs_
                                  : deliveredBps_ != 0 ? flightUsAt(deliveredBps_)
                                                       : 0;
        if (grew && flightUs > intervalUs_ * SLOW_FLIGHT_PERCENT / PERCENT) {
            state_ = State::Full;
            sinceUs_ = nowUs;
            return Turn::Full;
        }
    }

    // Rule B: a lumpy/crowded radio where each flight arrives quickly inside a burst, yet
    // delay still climbs over multiple intervals.
    const uint64_t crowdedAboveUs = std::max(CROWDED_INTERVALS * intervalUs_, CROWDED_MIN_US)
                                    << patience_;
    if (lateUs_ > crowdedAboveUs && lateUs_ > *firstLateUs_ + intervalUs_ && deliveredBps_ != 0 &&
        flightUsAt(deliveredBps_) > intervalUs_ * CROWDED_FLIGHT_PERCENT / PERCENT) {
        state_ = State::Easing;
        sinceUs_ = nowUs;
        easedAtUs_ = lateUs_;
        return Turn::Crowded;
    }
    return Turn::None;
}

PathWait::Turn PathWait::whileFull(bool allArrived, uint64_t nowUs) noexcept {
    const bool fast = quickestUs_ && *quickestUs_ < intervalUs_ / 2;
    // The last is for a viewer whose reports never say that it emptied.
    const bool timedOut = nowUs >= sinceUs_ && nowUs - sinceUs_ >= FULL_MAX_US;
    const bool ended = lateUs_ < fullAboveUs_ / 2 || allArrived || timedOut;
    if (!ended && !fast) return Turn::None;
    state_ = State::Watching;
    if (fast) return Turn::Widened;
    if (timedOut) {
        firstLateUs_.reset();
        shortest_ = {};
        shortest_.add(delayUs_, nowUs);
    }
    return Turn::Emptied;
}

PathWait::Turn PathWait::whileEasing(uint64_t nowUs) noexcept {
    if (lateUs_ < easedAtUs_ / 2) {
        state_ = State::Watching;
        firstLateUs_.reset();
        return Turn::Ours;
    }
    // Sending less shows once what was sent before has passed.
    if (nowUs < sinceUs_ || nowUs - sinceUs_ < EASING_US + easedAtUs_) return Turn::None;
    state_ = State::Watching;
    firstLateUs_.reset();
    patience_ = std::min(patience_ + 1, PATIENCE_MAX);
    patientSinceUs_ = nowUs;
    shortest_ = {};
    shortest_.add(delayUs_, nowUs);
    return Turn::Foreign;
}

} // namespace satellite::screen
