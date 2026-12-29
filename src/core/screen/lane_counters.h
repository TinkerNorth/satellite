// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure atomic lane telemetry counters (shared between net/screen_lane.h and
// core/screen/screen_api.h without pulling net/ headers into core/).
#pragma once

#include <atomic>
#include <cstdint>

namespace satellite::screen {

// What the lane counts, for /api/debug. Relaxed: a reader wants totals.
struct LaneCounters {
    using Counter = std::atomic<uint64_t>;
    Counter framesSent{0};
    Counter keyframesSent{0};
    Counter bytesSent{0};
    Counter datagramsSent{0};
    Counter datagramsNotSent{0}; // refused by the system or out of room for too long
    Counter parityShardsSent{0};
    Counter repairShardsSent{0};
    Counter framesSkipped{0}; // encoded and not sent
    Counter soundPacketsSent{0};
    Counter reportsReceived{0};
    Counter datagramsReceived{0};
    Counter refusedMalformed{0};
    Counter refusedUnknownStream{0};
    Counter refusedReplay{0};
    Counter refusedTag{0};
    Counter refusedNoRoom{0};   // the sender was too far behind to be told
    Counter pingsUnanswered{0}; // over PongLimit
};

inline void count(LaneCounters::Counter& counter, uint64_t by = 1) noexcept {
    counter.fetch_add(by, std::memory_order_relaxed);
}

} // namespace satellite::screen
