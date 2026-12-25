// SPDX-License-Identifier: LGPL-3.0-or-later

// Waits for whichever of a few sockets is ready first, for a time to come, or until another
// thread says that there is something to do.
#pragma once

#include "net/net_compat.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <span>

namespace satellite::net {

struct SocketWatch {
    SOCKET socket = INVALID_SOCKET;
    bool writing = false; // wait for room to write as well, or for a connection to be made
    bool ready = false;   // told by the wait: something can be read or written, or it failed
};

class SocketWait {
  public:
    using Clock = std::chrono::steady_clock;

    SocketWait();
    ~SocketWait();
    SocketWait(const SocketWait&) = delete;
    SocketWait& operator=(const SocketWait&) = delete;

    // One thread waits; without `until`, for as long as it takes. It may return early.
    void wait(std::span<SocketWatch> sockets, std::optional<Clock::time_point> until);
    // Any thread, at any time. The wait under way returns, or else the next one does.
    void wake() noexcept;

  private:
    void hush() noexcept;

    SOCKET bell_ = INVALID_SOCKET; // a datagram to itself wakes it
    std::atomic<bool> rung_{false};
};

} // namespace satellite::net
