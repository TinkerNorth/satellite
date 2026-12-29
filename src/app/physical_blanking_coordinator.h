// SPDX-License-Identifier: LGPL-3.0-or-later

// Physical display blanking & 15-second confirmation rollback coordinator.
// Shares ScreenService's single `screen.state` mutex (zero new locks, zero new
// lock-order edges) and executes all IDisplayTopologyPort/IPicturePort calls
// strictly off-lock on ThreadRole::ScreenWorker / Background (NEVER ScreenPicture).
#pragma once

#include "core/screen/picture_port.h"
#include "core/screen/vdisplay_recovery.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <string>

namespace satellite::screen {

class PhysicalBlankingCoordinator {
  public:
    explicit PhysicalBlankingCoordinator(int64_t confirmTimeoutMs) noexcept
        : confirmGuard_(confirmTimeoutMs) {}

    // ---- Lock-free request/flag operations ----
    void requestRestore() noexcept { requested_.store(true, std::memory_order_release); }
    bool takeRestoreRequested() noexcept { return requested_.exchange(false, std::memory_order_acq_rel); }
    bool isRestoreRequested() const noexcept { return requested_.load(std::memory_order_acquire); }

    // ---- Caller-locked (`screen.state`) state queries & mutations ----
    void beginPendingLocked(int64_t nowMs) noexcept { confirmGuard_.beginPending(nowMs); }
    bool confirmLocked(int64_t nowMs) noexcept { return confirmGuard_.confirm(nowMs); }
    void cancelLocked() noexcept { confirmGuard_.cancel(); }
    bool tickLocked(int64_t nowMs) noexcept { return confirmGuard_.tick(nowMs); }
    bool pendingLocked() const noexcept { return confirmGuard_.pending(); }
    int64_t remainingMsLocked(int64_t nowMs) const noexcept {
        return confirmGuard_.remainingMs(nowMs);
    }

    uint64_t nextRestoreGenLocked() const noexcept { return restoreDoneGen_ + 1U; }
    void markRestoredLocked() noexcept {
        confirmGuard_.cancel();
        ++restoreDoneGen_;
    }
    void notifyRestored() noexcept { restoreCv_.notify_all(); }

    void waitForRestore(TrackedMutex& mutex, uint64_t targetGen,
                        std::chrono::milliseconds timeout) {
        std::unique_lock<TrackedMutex> lock(mutex);
        restoreCv_.wait_for(lock, timeout,
                            [this, targetGen] { return restoreDoneGen_ >= targetGen; });
    }

    // Executes restore off-lock through `runOnPort` and reports whether both ports succeeded.
    struct RestoreOutcome {
        bool picOk = true;
        bool topoOk = true;
        bool stillBlanked = false;
        std::string error;
    };
    static RestoreOutcome runRestoreOffLock(IPicturePort& picturePort,
                                            IDisplayTopologyPort& topologyPort,
                                            const std::function<void(const std::function<void()>&)>& runOnPort);

  private:
    BlankingConfirmGuard confirmGuard_;
    std::atomic<bool> requested_{false};
    std::condition_variable_any restoreCv_;
    uint64_t restoreDoneGen_ = 0U;
};

} // namespace satellite::screen
