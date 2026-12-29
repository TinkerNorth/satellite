// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys/timed_wake.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#include <new>
#include <semaphore>

namespace {

struct LinuxTimedSemaphoreImpl {
    std::counting_semaphore<> semaphore{0};
};

} // namespace

TimedSemaphore::TimedSemaphore() {
    static_assert(sizeof(LinuxTimedSemaphoreImpl) <= sizeof(storage_));
    static_assert(alignof(LinuxTimedSemaphoreImpl) <= 8U);
    ::new (static_cast<void*>(storage_)) LinuxTimedSemaphoreImpl();
}

TimedSemaphore::~TimedSemaphore() {
    std::launder(reinterpret_cast<LinuxTimedSemaphoreImpl*>(storage_))->~LinuxTimedSemaphoreImpl();
}

void TimedSemaphore::release() noexcept {
    std::launder(reinterpret_cast<LinuxTimedSemaphoreImpl*>(storage_))->semaphore.release();
}

void TimedSemaphore::acquire() noexcept {
    std::launder(reinterpret_cast<LinuxTimedSemaphoreImpl*>(storage_))->semaphore.acquire();
}

void TimedSemaphore::acquireFor(std::chrono::nanoseconds limit) noexcept {
    [[maybe_unused]] const bool released =
        std::launder(reinterpret_cast<LinuxTimedSemaphoreImpl*>(storage_))
            ->semaphore.try_acquire_for(limit);
}

namespace satellite::detail {

void cpuSpinPause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

} // namespace satellite::detail
