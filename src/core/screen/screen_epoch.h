// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace satellite::screen {

// The PC's screen epoch: one number for every client, moved by whoever changes
// what GET /api/screen shows and read by the receive thread at each heartbeat.
// Never 0, which a client sends for "nothing read yet".
class ScreenEpoch {
  public:
    explicit ScreenEpoch(uint32_t start = 1) noexcept : value_(start != 0 ? start : 1) {}

    uint32_t current() const noexcept { return value_.load(std::memory_order_acquire); }

    // The epoch after the move. The state it stands for is written first.
    uint32_t move() noexcept {
        uint32_t before = value_.load(std::memory_order_relaxed);
        while (!value_.compare_exchange_weak(before, following(before), std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {}
        return following(before);
    }

  private:
    static uint32_t following(uint32_t epoch) noexcept {
        return epoch == UINT32_MAX ? 1 : epoch + 1;
    }

    std::atomic<uint32_t> value_;
};

} // namespace satellite::screen
