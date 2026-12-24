// SPDX-License-Identifier: LGPL-3.0-or-later

// A semaphore whose timed wait ends on time: a futex with a deadline.
#pragma once

#include <chrono>
#include <semaphore>

class TimedSemaphore {
  public:
    void release() noexcept { semaphore_.release(); }
    void acquire() noexcept { semaphore_.acquire(); }
    // Returns early when it was released.
    void acquireFor(std::chrono::nanoseconds limit) noexcept {
        // Released or not, the caller looks for itself.
        [[maybe_unused]] const bool released = semaphore_.try_acquire_for(limit);
    }

  private:
    std::counting_semaphore<> semaphore_{0};
};
