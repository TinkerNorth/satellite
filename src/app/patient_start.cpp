// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/patient_start.h"

#include "core/own_file_policy.h"
#include "core/tracked_mutex.h"

#include <cstdint>

namespace satellite::app {

void PatientStart::start() {
    if (!isAllStarted()) thread_ = std::thread(&PatientStart::keepStarting, this);
}

bool PatientStart::isAllStarted() {
    std::erase_if(left_, [](const Step& step) { return step(); });
    return left_.empty();
}

void PatientStart::keepStarting() {
    ScopedThreadRole role(ThreadRole::Background);
    for (uint32_t failures = 1;; ++failures) {
        std::unique_lock<std::mutex> lk(mtx_);
        changed_.wait_for(lk, retryDelayAfter(failures),
                          [this] { return isNudged_ || isStopped_; });
        if (isStopped_) return;
        isNudged_ = false;
        lk.unlock();
        if (isAllStarted()) return;
    }
}

void PatientStart::nudge() {
    const std::lock_guard<std::mutex> lk(mtx_);
    isNudged_ = true;
    changed_.notify_all();
}

void PatientStart::stop() {
    {
        const std::lock_guard<std::mutex> lk(mtx_);
        isStopped_ = true;
        changed_.notify_all();
    }
    if (thread_.joinable()) thread_.join();
}

} // namespace satellite::app
