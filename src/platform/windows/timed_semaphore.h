// SPDX-License-Identifier: LGPL-3.0-or-later

// A semaphore whose timed wait ends on time. Every ordinary timed wait on Windows
// is rounded up to the system timer, 15.6 ms unless a program raised it; a
// high-resolution waitable timer is not, and changes nothing for the rest of the PC.
#pragma once

// Before <windows.h>, which otherwise pulls in the first Winsock and breaks every
// file that includes the second one after this header.
#include <winsock2.h>

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

class TimedSemaphore {
  public:
    TimedSemaphore()
        : semaphore_(CreateSemaphoreW(nullptr, 0, LONG_MAX, nullptr)),
          timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_ALL_ACCESS)) {
        // Before Windows 10 1803 the flag is unknown; the ordinary timer still works.
        if (timer_ == nullptr) {
            timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
    }
    ~TimedSemaphore() {
        if (timer_ != nullptr) CloseHandle(timer_);
        if (semaphore_ != nullptr) CloseHandle(semaphore_);
    }
    TimedSemaphore(const TimedSemaphore&) = delete;
    TimedSemaphore& operator=(const TimedSemaphore&) = delete;

    void release() noexcept { ReleaseSemaphore(semaphore_, 1, nullptr); }
    void acquire() noexcept { WaitForSingleObject(semaphore_, INFINITE); }
    // Returns early when it was released.
    void acquireFor(std::chrono::nanoseconds limit) noexcept {
        LARGE_INTEGER due{};
        // Guard sub-100 ns remainders so relative waitable timer due time is never 0.
        due.QuadPart = -std::max<LONGLONG>(1LL, static_cast<LONGLONG>(limit.count() / 100LL));
        if (timer_ == nullptr ||
            SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) == FALSE) {
            WaitForSingleObject(semaphore_, static_cast<DWORD>(limit.count() / 1'000'000));
            return;
        }
        const std::array<HANDLE, 2> either{semaphore_, timer_};
        WaitForMultipleObjects(static_cast<DWORD>(either.size()), either.data(), FALSE, INFINITE);
    }

  private:
    HANDLE semaphore_;
    HANDLE timer_;
};
