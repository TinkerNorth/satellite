// SPDX-License-Identifier: LGPL-3.0-or-later

// A semaphore whose timed wait ends on time. libc++'s own polls with a growing
// sleep between looks, so it can answer milliseconds late.
#pragma once

#include <mach/mach_init.h>
#include <mach/semaphore.h>
#include <mach/sync_policy.h>
#include <mach/task.h>

#include <chrono>
#include <cstdint>

class TimedSemaphore {
  public:
    TimedSemaphore() { semaphore_create(mach_task_self(), &semaphore_, SYNC_POLICY_FIFO, 0); }
    ~TimedSemaphore() { semaphore_destroy(mach_task_self(), semaphore_); }
    TimedSemaphore(const TimedSemaphore&) = delete;
    TimedSemaphore& operator=(const TimedSemaphore&) = delete;

    void release() noexcept { semaphore_signal(semaphore_); }
    void acquire() noexcept {
        while (semaphore_wait(semaphore_) == KERN_ABORTED) {}
    }
    // Returns early when it was released, and may return early for no reason.
    void acquireFor(std::chrono::nanoseconds limit) noexcept {
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(limit);
        const mach_timespec_t wait{static_cast<unsigned int>(seconds.count()),
                                   static_cast<clock_res_t>((limit - seconds).count())};
        semaphore_timedwait(semaphore_, wait);
    }

  private:
    semaphore_t semaphore_ = SEMAPHORE_NULL;
};
