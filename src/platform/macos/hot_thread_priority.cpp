// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys/hot_thread_priority.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <cstdint>

HotThreadPriority::HotThreadPriority(const wchar_t* mmcssTask) {
    (void)mmcssTask;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    // Request a real-time Mach time-constraint policy for sub-ms media/capture wakeups.
    // Use pthread_mach_thread_np (borrowed port, never leaks a Mach send right).
    mach_timebase_info_data_t tb{};
    if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer != 0U && tb.denom != 0U) {
        const auto nsToAbs = [&](uint64_t ns) noexcept -> uint32_t {
            return static_cast<uint32_t>((ns * tb.denom) / tb.numer);
        };
        thread_time_constraint_policy_data_t policy{};
        policy.period = nsToAbs(4'000'000ULL);      // 4 ms nominal cadence
        policy.computation = nsToAbs(1'500'000ULL); // 1.5 ms compute budget
        policy.constraint = nsToAbs(3'000'000ULL);  // 3.0 ms deadline
        policy.preemptible = 1;
        static_cast<void>(thread_policy_set(
            pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
            reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT));
    }
}

HotThreadPriority::~HotThreadPriority() { (void)handle_; }
