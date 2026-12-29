// SPDX-License-Identifier: LGPL-3.0-or-later

// Cold-path control synchronization for the UDP input receiver (rebind backoff,
// listening-state callback, and maintenance wakeup). Split out of receiver.cpp
// so the hot-path datagram loop TU stays 100% free of std::mutex and
// std::condition_variable (ERR-R4-06 / ERR-R4-W08 / Law A4).
#pragma once

#include "net/receive_wake.h"

#include <atomic>
#include <chrono>
#include <functional>

namespace satellite::net::detail {

ReceiveWake& receiverWake() noexcept;
std::atomic<bool>& maintSleepingFlag() noexcept;
void notifyListeningStateChanged();
void waitRebindBackoff(std::chrono::milliseconds delay, const std::atomic<bool>& running);
void drainMaintWake() noexcept;
void waitMaintIdle(bool idle, std::chrono::milliseconds activeTick);

} // namespace satellite::net::detail
