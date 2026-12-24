// SPDX-License-Identifier: LGPL-3.0-or-later

// The lane's receive thread. It blocks in the socket, opens each datagram and hands
// what was inside to the send thread. Per datagram it takes no lock, allocates
// nothing and logs nothing: whatever it refuses, it counts.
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
        LaneInboundRing& inbound;
        LaneCounters& counters;
        TimedWake& sender;
        PassCount& pass;
    };
    explicit ScreenReceiver(const Shared& shared) : shared_(shared) {}

    // Until the socket says it is closing.
    void run() noexcept;

  private:
    void take(std::span<uint8_t> datagram, const MediaAddress& from) noexcept;

    Shared shared_;
    // Any UDP datagram fits, so an oversized one is an ordinary refusal and not an
    // error of the socket, as Windows makes of one that does not.
    std::array<uint8_t, 65536> buffer_{};
};

} // namespace satellite::screen
