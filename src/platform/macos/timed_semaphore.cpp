// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys/timed_wake.h"

#include <mach/mach_init.h>
#include <mach/semaphore.h>
#include <mach/sync_policy.h>
#include <mach/task.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#include <cstdint>
#include <new>

namespace {

struct MacTimedSemaphoreImpl {
    semaphore_t semaphore = SEMAPHORE_NULL;

    MacTimedSemaphoreImpl() { semaphore_create(mach_task_self(), &semaphore, SYNC_POLICY_FIFO, 0); }

    ~MacTimedSemaphoreImpl() { semaphore_destroy(mach_task_self(), semaphore); }
};

} // namespace

TimedSemaphore::TimedSemaphore() {
    static_assert(sizeof(MacTimedSemaphoreImpl) <= sizeof(storage_));
    static_assert(alignof(MacTimedSemaphoreImpl) <= 8U);
    ::new (static_cast<void*>(storage_)) MacTimedSemaphoreImpl();
}

TimedSemaphore::~TimedSemaphore() {
    std::launder(reinterpret_cast<MacTimedSemaphoreImpl*>(storage_))->~MacTimedSemaphoreImpl();
}

void TimedSemaphore::release() noexcept {
    auto* impl = std::launder(reinterpret_cast<MacTimedSemaphoreImpl*>(storage_));
    semaphore_signal(impl->semaphore);
}

void TimedSemaphore::acquire() noexcept {
    auto* impl = std::launder(reinterpret_cast<MacTimedSemaphoreImpl*>(storage_));
    while (semaphore_wait(impl->semaphore) == KERN_ABORTED) {}
}

void TimedSemaphore::acquireFor(std::chrono::nanoseconds limit) noexcept {
    auto* impl = std::launder(reinterpret_cast<MacTimedSemaphoreImpl*>(storage_));
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(limit);
    const mach_timespec_t wait{static_cast<unsigned int>(seconds.count()),
                               static_cast<clock_res_t>((limit - seconds).count())};
    semaphore_timedwait(impl->semaphore, wait);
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
