// SPDX-License-Identifier: LGPL-3.0-or-later

// Wakes one thread that also has a time to wake by. Like core/worker_wake.h it
// takes no lock, and it costs the notifier a system call only when that thread is
// asleep. (Any thread may notify; one waits.)
#pragma once

#include "timed_semaphore.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace satellite {

namespace detail {
inline void cpuSpinPause() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    _mm_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
#if defined(_MSC_VER)
    __yield();
#else
    __asm__ __volatile__("yield" ::: "memory");
#endif
#else
    std::this_thread::yield();
#endif
}

#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr size_t WAKE_CACHE_LINE = 128;
#else
inline constexpr size_t WAKE_CACHE_LINE = 64;
#endif
} // namespace detail

class TimedWake {
  public:
    using Clock = std::chrono::steady_clock;

    void notify() noexcept {
        pending_.value.store(true, std::memory_order_seq_cst);
        if (sleeping_.load(std::memory_order_seq_cst) &&
            sleeping_.exchange(false, std::memory_order_seq_cst)) {
            semaphore_.value.release();
        }
    }

    // Returns once notified since the last return, or at `until`. What was written
    // before the notify is visible after.
    void wait(std::optional<Clock::time_point> until) noexcept {
        uint32_t spinIters = 0;
        while (!pending_.value.exchange(false, std::memory_order_seq_cst)) {
            if (!until) {
                sleep(std::nullopt);
                spinIters = 0;
                continue;
            }
            const Clock::duration left = *until - Clock::now();
            if (left <= Clock::duration::zero()) return;
            // No system wakes a thread reliably inside a millisecond: use a hybrid
            // pause loop for tight sub-ms bursts without burning syscalls on every tick.
            if (left <= SPIN_BELOW) {
                if ((++spinIters & 63U) == 0U && left > TIGHT_SPIN_BELOW) {
                    std::this_thread::yield();
                } else {
                    detail::cpuSpinPause();
                }
            } else {
                spinIters = 0;
                sleep(left - SPIN_BELOW / 2);
            }
        }
    }

  private:
    // LIVE-SAT-5: engage Windows high-res waitable timer / futex / Mach semaphore
    // during 500-850 us paced bursts instead of busy-spinning up to 1000 us.
    static constexpr std::chrono::microseconds SPIN_BELOW{200};
    static constexpr std::chrono::microseconds TIGHT_SPIN_BELOW{80};

    void sleep(std::optional<Clock::duration> limit) noexcept {
        sleeping_.store(true, std::memory_order_seq_cst);
        if (!pending_.value.load(std::memory_order_seq_cst)) {
            if (limit) {
                semaphore_.value.acquireFor(*limit);
            } else {
                semaphore_.value.acquire();
            }
        }
        // A release that raced with this leaves one early return behind, which the
        // loop above absorbs.
        sleeping_.store(false, std::memory_order_seq_cst);
    }

    struct PaddedSemaphore {
        TimedSemaphore value;
        std::array<uint8_t, detail::WAKE_CACHE_LINE> pad{};
    };
    struct PaddedFlag {
        std::atomic<bool> value{false};
        std::array<uint8_t, detail::WAKE_CACHE_LINE> pad{};
    };

    PaddedSemaphore semaphore_;
    PaddedFlag pending_;
    std::atomic<bool> sleeping_{false};
};

} // namespace satellite
