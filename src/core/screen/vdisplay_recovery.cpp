// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_recovery.h"

#include <algorithm>

namespace satellite::screen {

const char* vdisplayRecoveryActionName(VDisplayRecoveryAction action) noexcept {
    switch (action) {
    case VDisplayRecoveryAction::None:
        return "none";
    case VDisplayRecoveryAction::ResetEncoderInPlace:
        return "resetEncoderInPlace";
    case VDisplayRecoveryAction::RecycleSwapChainPool:
        return "recycleSwapChainPool";
    case VDisplayRecoveryAction::ConsoleWakeRecommitMode:
        return "consoleWakeRecommitMode";
    case VDisplayRecoveryAction::DowngradeToVirtualCapture:
        return "downgradeToVirtualCapture";
    case VDisplayRecoveryAction::RecycleSoftwareDevice:
        return "recycleSoftwareDevice";
    case VDisplayRecoveryAction::FallbackToPhysicalMirror:
        return "fallbackToPhysicalMirror";
    case VDisplayRecoveryAction::FailStream:
        return "failStream";
    }
    return "none";
}

void VDisplayRecoveryLadder::reset(DisplayStrategy configured) noexcept {
    configured_ = configured;
    level_ = 0U;
    bypassDisabled_ = false;
    downgradedToVirtualCapture_ = false;
    swDeviceRecyclesUsed_ = 0U;
}

void VDisplayRecoveryLadder::onFrameDelivered() noexcept {
    // Transient Levels 1..3 reset when frames flow again; session-wide safety
    // flags (bypassDisabled_, swDeviceRecyclesUsed_, downgradedToVirtualCapture_)
    // remain sticky for the rest of the session to avoid thrashing.
    if (level_ <= 3U) level_ = 0U;
}

bool VDisplayRecoveryLadder::onBypassHoldMeasured(uint32_t holdUs) noexcept {
    if (holdUs > VDISPLAY_BYPASS_HOLD_CAP_US) {
        bypassDisabled_ = true;
        return true;
    }
    return false;
}

VDisplayRecoveryStep VDisplayRecoveryLadder::terminalStep() noexcept {
    level_ = 6U;
    if (configured_ == DisplayStrategy::Auto) {
        return {VDisplayRecoveryAction::FallbackToPhysicalMirror, 6U, true, true, true};
    }
    return {VDisplayRecoveryAction::FailStream, 6U, true, true, false};
}

VDisplayRecoveryStep
VDisplayRecoveryLadder::onStallProgress(uint32_t owedMs,
                                        uint32_t consecutiveEmptyOutputs) noexcept {
    if (downgradedToVirtualCapture_) {
        if (owedMs >= VDISPLAY_STALL_LEVEL3_MS) return terminalStep();
        return {};
    }

    if (level_ < 1U && (owedMs >= VDISPLAY_STALL_LEVEL1_MS ||
                        consecutiveEmptyOutputs >= VDISPLAY_EMPTY_OUTPUT_TRIGGER)) {
        level_ = 1U;
        return {VDisplayRecoveryAction::ResetEncoderInPlace, 1U, false, false, false};
    }

    if (level_ < 2U && owedMs >= VDISPLAY_STALL_LEVEL2_MS) {
        level_ = 2U;
        bypassDisabled_ = true;
        return {VDisplayRecoveryAction::RecycleSwapChainPool, 2U, true, false, false};
    }

    if (level_ < 3U && owedMs >= VDISPLAY_STALL_LEVEL3_MS) {
        level_ = 3U;
        return {VDisplayRecoveryAction::ConsoleWakeRecommitMode, 3U, bypassDisabled_, false, false};
    }

    if (level_ == 3U && owedMs >= VDISPLAY_STALL_LEVEL3_MS + VDISPLAY_STALL_LEVEL1_MS) {
        return onDriverEncoderWedge();
    }

    return {};
}

VDisplayRecoveryStep VDisplayRecoveryLadder::onDriverEncoderWedge() noexcept {
    if (!downgradedToVirtualCapture_ && configured_ == DisplayStrategy::Auto) {
        level_ = 4U;
        downgradedToVirtualCapture_ = true;
        bypassDisabled_ = true;
        return {VDisplayRecoveryAction::DowngradeToVirtualCapture, 4U, true, false, true};
    }
    // Explicitly pinned virtual_driver_encode never silently downgrades.
    return terminalStep();
}

VDisplayRecoveryStep VDisplayRecoveryLadder::onHostDeviceDeparture() noexcept {
    if (swDeviceRecyclesUsed_ < VDISPLAY_MAX_SWDEVICE_RECYCLES) {
        swDeviceRecyclesUsed_++;
        level_ = 5U;
        bypassDisabled_ = true;
        return {VDisplayRecoveryAction::RecycleSoftwareDevice, 5U, true, false, true};
    }
    return terminalStep();
}

void BlankingConfirmGuard::beginPending(int64_t nowMs) noexcept {
    state_ = BlankingConfirmState::Pending;
    deadlineMs_ = nowMs + timeoutMs_;
}

bool BlankingConfirmGuard::confirm(int64_t nowMs) noexcept {
    if (state_ != BlankingConfirmState::Pending) return false;
    if (nowMs > deadlineMs_) {
        state_ = BlankingConfirmState::RolledBack;
        deadlineMs_ = 0;
        return false;
    }
    state_ = BlankingConfirmState::Confirmed;
    deadlineMs_ = 0;
    return true;
}

void BlankingConfirmGuard::cancel() noexcept {
    state_ = BlankingConfirmState::Idle;
    deadlineMs_ = 0;
}

bool BlankingConfirmGuard::tick(int64_t nowMs) noexcept {
    if (state_ != BlankingConfirmState::Pending) return false;
    if (nowMs < deadlineMs_) return false;
    state_ = BlankingConfirmState::RolledBack;
    deadlineMs_ = 0;
    return true;
}

int64_t BlankingConfirmGuard::remainingMs(int64_t nowMs) const noexcept {
    if (state_ != BlankingConfirmState::Pending) return 0;
    return std::max<int64_t>(0, deadlineMs_ - nowMs);
}

} // namespace satellite::screen
