// SPDX-License-Identifier: LGPL-3.0-or-later

// Wakes one thread that also has a time to wake by. Like core/worker_wake.h it
// takes no lock, and it costs the notifier a system call only when that thread is
// asleep. (Any thread may notify; one waits.)
#pragma once

#include "timed_semaphore.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

namespace satellite {

class TimedWake {
  public:
    using Clock = std::chrono::steady_clock;

    void notify() noexcept {
        pending_.store(true, std::memory_order_seq_cst);
        if (sleeping_.load(std::memory_order_seq_cst) &&
            sleeping_.exchange(false, std::memory_order_seq_cst)) {
            semaphore_.release();
        }
    }

    // Returns once notified since the last return, or at `until`. What was written
    // before the notify is visible after.
    void wait(std::optional<Clock::time_point> until) noexcept {
        while (!pending_.exchange(false, std::memory_order_seq_cst)) {
            if (!until) {
                sleep(std::nullopt);
                continue;
            }
            const Clock::duration left = *until - Clock::now();
            if (left <= Clock::duration::zero()) return;
            // No system wakes a thread reliably inside a millisecond.
            if (left <= SPIN_BELOW) {
                std::this_thread::yield();
            } else {
                sleep(left - SPIN_BELOW / 2);
            }
        }
    }

  private:
    static constexpr std::chrono::microseconds SPIN_BELOW{1000};

    void sleep(std::optional<Clock::duration> limit) noexcept {
        sleeping_.store(true, std::memory_order_seq_cst);
        if (!pending_.load(std::memory_order_seq_cst)) {
            if (limit) {
                semaphore_.acquireFor(*limit);
            } else {
                semaphore_.acquire();
            }
        }
        // A release that raced with this leaves one early return behind, which the
        // loop above absorbs.
        sleeping_.store(false, std::memory_order_seq_cst);
    }

    TimedSemaphore semaphore_;
    std::atomic<bool> pending_{false};
    std::atomic<bool> sleeping_{false};
};

} // namespace satellite
