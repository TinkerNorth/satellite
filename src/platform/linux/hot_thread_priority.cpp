// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sys/hot_thread_priority.h"

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

HotThreadPriority::HotThreadPriority(const wchar_t* mmcssTask) {
    (void)mmcssTask;
    // Prefer SCHED_FIFO (CAP_SYS_NICE / RLIMIT_RTPRIO) with graceful fallback to
    // nice -10 so media/capture/input threads preempt heavy game CPU load.
    sched_param sp{};
    sp.sched_priority = 20;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
        static_cast<void>(::setpriority(PRIO_PROCESS, tid, -10));
    }
}

HotThreadPriority::~HotThreadPriority() { (void)handle_; }
