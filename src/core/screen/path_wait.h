// SPDX-License-Identifier: LGPL-3.0-or-later

// How long the stream's datagrams wait on the way, and what that wait is: the stream
// itself, faster than the path, or somebody else's. The two look alike in the delay; what
// tells them apart is how long the path takes for one flight, and whether the wait goes
// when less is sent (docs/contract.md, "A path that is behind"; the numbers are in
// docs/ARCHITECTURE.md, "Screen"). Pure: time comes in with each call, as microseconds of
// the host's stream clock.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/path_estimator.h"
#include "core/screen/stream_params.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

// A flight as the path sees it: data, parity and headers.
struct PathFlight {
    uint32_t frame = 0;
    uint32_t datagrams = 0;
    uint32_t datagramBytes = 0;
    uint32_t lastPacket = 0; // the low half of its packet number, as reports have it
    uint64_t paceBps = 0;    // 0: sent in one burst; otherwise datagrams 33+ left at this rate
};

class PathWait {
  public:
    // What a report changed.
    enum class Turn : uint8_t {
        None,
        Full,    // the path is slower than the stream: nothing may be sent until it is empty
        Emptied, // it is
        Widened, // it is, and a flight came through so fast that the path is wide again
        Crowded, // each flight comes fast and the wait grows all the same: send half for a moment
        Ours,    // the wait went with it, so it was the stream's
        Foreign, // it stayed, so it is not
    };

    explicit PathWait(uint32_t frameIntervalUs) noexcept;

    void setPacingMode(PacingMode mode) noexcept;
    PacingMode pacingMode() const noexcept { return pacingMode_; }
    uint64_t fullAboveUs() const noexcept { return fullAboveUs_; }

    void onFlightSent(const PathFlight& flight) noexcept;
    Turn onReport(const ReportMessage& report, uint64_t nowUs) noexcept;

    // Between Full and what ends it.
    bool full() const noexcept { return state_ == State::Full; }
    // What the path was seen to carry since the wait began. 0: not known.
    uint64_t carriedBps() const noexcept { return quickestUs_ ? quickestBps_ : deliveredBps_; }
    uint64_t deliveredBps() const noexcept { return deliveredBps_; }
    uint64_t lateUs() const noexcept { return lateUs_; }

  private:
    enum class State : uint8_t { Watching, Full, Easing };
    struct Sent {
        PathFlight flight;
        uint64_t bytesThrough = 0; // of all flights up to and with this one
    };
    // More than are on the way at once: over a quarter of a second at 240 a second.
    static constexpr size_t FLIGHTS = 64;

    Turn watch(bool all, uint64_t nowUs) noexcept;
    Turn whileFull(bool allArrived, uint64_t nowUs) noexcept;
    Turn whileEasing(uint64_t nowUs) noexcept;
    void begin(const ReportMessage& report) noexcept;
    void readDelivered(const ReportMessage& report) noexcept;
    void readFlights(const ReportMessage& report) noexcept;
    bool allArrived(const ReportMessage& report) const noexcept;
    std::optional<uint64_t> bytesThrough(uint32_t packet) const noexcept;
    uint64_t flightUsAt(uint64_t bitsPerSecond) const noexcept;
    const Sent& newest() const noexcept { return sent_[newest_ % FLIGHTS]; }

    uint64_t intervalUs_;
    uint64_t fullAboveUs_;
    PacingMode pacingMode_ = PacingMode::Balanced;
    std::array<Sent, FLIGHTS> sent_{};
    uint32_t newest_ = 0; // counts the flights; 0: none yet

    State state_ = State::Watching;
    WindowedMinimum shortest_;
    std::optional<uint32_t> clockOffset_; // of the first echo; delays are relative to it
    int64_t delayUs_ = 0;                 // of the newest datagram
    uint64_t lateUs_ = 0;

    // Of the wait there is, from the first report that was later than an interval.
    std::optional<uint64_t> firstLateUs_;
    uint32_t fromArrivalUs_ = 0;
    uint32_t fromReceived_ = 0;
    uint32_t fromPacket_ = 0;
    std::optional<uint64_t> quickestUs_; // the shortest time the path took for a whole flight
    uint64_t quickestBps_ = 0;
    uint64_t deliveredBps_ = 0;
    bool pacedArrival_ = false; // a paced flight arrived as fast as it left since the wait began

    uint64_t sinceUs_ = 0;   // Full or Easing
    uint64_t easedAtUs_ = 0; // how late it was when Easing began
    uint32_t patience_ = 0;  // waits in a row that were somebody else's
    uint64_t patientSinceUs_ = 0;
};

} // namespace satellite::screen
