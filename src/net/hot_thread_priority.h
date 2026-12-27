// SPDX-License-Identifier: LGPL-3.0-or-later

// Runs the calling thread ahead of ordinary work for as long as this lives.
#pragma once

#ifdef _WIN32
#include "net/net_compat.h"

#include <avrt.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

class HotThreadPriority {
  public:
    explicit HotThreadPriority(const wchar_t* mmcssTask = L"Games") {
#ifdef _WIN32
        // MMCSS keeps the thread scheduled under load without a priority that
        // competes with the system's own interrupt work.
        DWORD taskIndex = 0;
        task_ =
            AvSetMmThreadCharacteristicsW(mmcssTask != nullptr ? mmcssTask : L"Games", &taskIndex);
        if (task_ == nullptr) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#elif defined(__APPLE__)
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
#elif defined(__linux__)
        (void)mmcssTask;
        // Prefer SCHED_FIFO (CAP_SYS_NICE / RLIMIT_RTPRIO) with graceful fallback to
        // nice -10 so media/capture/input threads preempt heavy game CPU load.
        sched_param sp{};
        sp.sched_priority = 20;
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
            const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
            static_cast<void>(::setpriority(PRIO_PROCESS, tid, -10));
        }
#else
        (void)mmcssTask;
#endif
    }
    ~HotThreadPriority() {
#ifdef _WIN32
        if (task_ != nullptr) AvRevertMmThreadCharacteristics(task_);
#endif
    }
    HotThreadPriority(const HotThreadPriority&) = delete;
    HotThreadPriority& operator=(const HotThreadPriority&) = delete;

#ifdef _WIN32
  private:
    HANDLE task_ = nullptr;
#endif
};
