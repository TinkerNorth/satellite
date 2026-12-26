// SPDX-License-Identifier: LGPL-3.0-or-later

// The lane's receive thread. It blocks in the socket, demuxes each datagram by first
// byte per RFC 7983 (STUN 0..3, DTLS 20..63, SRTCP 128..191, native media lane 192..255),
// opens authenticated datagrams in place, and hands them over without locks, heap
// allocations, or logging.
#pragma once

#include "net/screen_lanes.h"

#include <array>
#include <cstdint>
#include <span>

namespace satellite::screen {

class ScreenReceiver {
  public:
    struct Shared {
        IMediaSocket& socket;
        const LaneTable& table;
        const std::atomic<CastLane*>& cast;
        LaneInboundRing& inbound;
        LaneCounters& counters;
        TimedWake& sender;
        PassCount& pass;
        PictureLink::Wake changed;
    };
    explicit ScreenReceiver(const Shared& shared) : shared_(shared) {}

    // Until the socket says it is closing.
    void run() noexcept;

  private:
    void take(std::span<uint8_t> datagram, const MediaAddress& from) noexcept;
    void takeNative(std::span<uint8_t> datagram, const MediaAddress& from,
                    ScreenLane::Clock::time_point arrivedAt) noexcept;
    void takeCastStun(std::span<const uint8_t> datagram, const MediaAddress& from,
                      ScreenLane::Clock::time_point arrivedAt) noexcept;
    void takeCastDtls(std::span<const uint8_t> datagram, const MediaAddress& from) noexcept;
    void takeCastSrtcp(std::span<uint8_t> datagram, const MediaAddress& from,
                       ScreenLane::Clock::time_point arrivedAt) noexcept;

    Shared shared_;
    // Any UDP datagram fits, so an oversized one is an ordinary refusal and not an
    // error of the socket, as Windows makes of one that does not.
    std::array<uint8_t, 65536> buffer_{};
};

} // namespace satellite::screen
