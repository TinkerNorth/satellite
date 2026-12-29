// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys/timed_wake.h"

#include <winsock2.h>

#include <windows.h>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

#include <algorithm>
#include <array>
#include <climits>
#include <new>
#include <type_traits>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {

struct WinTimedSemaphoreImpl {
    HANDLE semaphore = nullptr;
    HANDLE timer = nullptr;

    WinTimedSemaphoreImpl()
        : semaphore(CreateSemaphoreW(nullptr, 0, LONG_MAX, nullptr)),
          timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS)) {
        // Before Windows 10 1803 the flag is unknown; the ordinary timer still works.
        if (timer == nullptr) {
            timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
    }

    ~WinTimedSemaphoreImpl() {
        if (timer != nullptr) { CloseHandle(timer); }
        if (semaphore != nullptr) { CloseHandle(semaphore); }
    }
};

} // namespace

TimedSemaphore::TimedSemaphore() {
    static_assert(sizeof(WinTimedSemaphoreImpl) <= sizeof(storage_));
    static_assert(alignof(WinTimedSemaphoreImpl) <= 8U);
    ::new (static_cast<void*>(storage_)) WinTimedSemaphoreImpl();
}

TimedSemaphore::~TimedSemaphore() {
    std::launder(reinterpret_cast<WinTimedSemaphoreImpl*>(storage_))->~WinTimedSemaphoreImpl();
}

void TimedSemaphore::release() noexcept {
    auto* impl = std::launder(reinterpret_cast<WinTimedSemaphoreImpl*>(storage_));
    ReleaseSemaphore(impl->semaphore, 1, nullptr);
}

void TimedSemaphore::acquire() noexcept {
    auto* impl = std::launder(reinterpret_cast<WinTimedSemaphoreImpl*>(storage_));
    WaitForSingleObject(impl->semaphore, INFINITE);
}

void TimedSemaphore::acquireFor(std::chrono::nanoseconds limit) noexcept {
    auto* impl = std::launder(reinterpret_cast<WinTimedSemaphoreImpl*>(storage_));
    LARGE_INTEGER due{};
    // Guard sub-100 ns remainders so relative waitable timer due time is never 0.
    due.QuadPart = -std::max<LONGLONG>(1LL, static_cast<LONGLONG>(limit.count() / 100LL));
    if (impl->timer == nullptr ||
        SetWaitableTimer(impl->timer, &due, 0, nullptr, nullptr, FALSE) == FALSE) {
        WaitForSingleObject(impl->semaphore, static_cast<DWORD>(limit.count() / 1'000'000));
        return;
    }
    const std::array<HANDLE, 2> either{impl->semaphore, impl->timer};
    WaitForMultipleObjects(static_cast<DWORD>(either.size()), either.data(), FALSE, INFINITE);
}

namespace satellite::detail {

void cpuSpinPause() noexcept {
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

} // namespace satellite::detail
