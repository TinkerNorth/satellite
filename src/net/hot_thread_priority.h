// SPDX-License-Identifier: LGPL-3.0-or-later

// Runs the calling thread ahead of ordinary work for as long as this lives.
#pragma once

#ifdef _WIN32
#include "net/net_compat.h"

#include <avrt.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif

class HotThreadPriority {
  public:
    HotThreadPriority() {
#ifdef _WIN32
        // MMCSS keeps the thread scheduled under load without a priority that
        // competes with the system's own interrupt work.
        DWORD taskIndex = 0;
        task_ = AvSetMmThreadCharacteristicsW(L"Games", &taskIndex);
        if (task_ == nullptr) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#elif defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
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
