// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/tracked_mutex.h"
#include "net/net_compat.h"

#include <cstdint>
#include <semaphore>

// Gets a thread out of a blocking receive on a socket, whose only end is a datagram.
class ReceiveWake {
  public:
    ReceiveWake() noexcept = default;
    void arm(SOCKET sock, uint16_t port);
    // The receiving thread touches the socket no more. It takes no lock; whoever closes
    // the socket calls disarm first, unless it is the thread that called wake.
    void leave() noexcept { left_.release(); }
    // leave, and once this returns no wake touches the socket either.
    void disarm();
    // Returns once the thread left, or after a second of trying.
    void wake();

  private:
    TrackedMutex mtx_{"receive.wake"};
    std::counting_semaphore<> left_{0};
    SOCKET sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
};
