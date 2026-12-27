// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure stall-recovery ladder for SatelliteVDisplay in-driver encode (6 levels
// with 100 ms zero-copy bypass ceiling) AND 15-second first-enable confirmation
// rollback guard for physical monitor blanking (Layer 4 safety stack).
#pragma once

#include "core/screen/display_strategy_policy.h"

#include <cstdint>

namespace satellite::screen {

inline constexpr uint32_t VDISPLAY_STALL_LEVEL1_MS = 1000U;
inline constexpr uint32_t VDISPLAY_STALL_LEVEL2_MS = 2000U;
inline constexpr uint32_t VDISPLAY_STALL_LEVEL3_MS = 3000U;
inline constexpr uint32_t VDISPLAY_EMPTY_OUTPUT_TRIGGER = 3U;
inline constexpr uint32_t VDISPLAY_BYPASS_HOLD_CAP_US = 100'000U; // 100 ms
inline constexpr uint32_t VDISPLAY_MAX_SWDEVICE_RECYCLES = 1U;
inline constexpr int64_t BLANKING_CONFIRM_TIMEOUT_MS = 15'000;

enum class VDisplayRecoveryAction : uint8_t {
    None = 0,
    ResetEncoderInPlace = 1,       // Level 1: reset encoder & force IDR
    RecycleSwapChainPool = 2,      // Level 2: recreate D3D11 + 3-slot pool, disable bypass
    ConsoleWakeRecommitMode = 3,   // Level 3: wake console & re-commit virtual display mode
    DowngradeToVirtualCapture = 4, // Level 4: keep VDD alive, switch to DXGI DD in host
    RecycleSoftwareDevice = 5,     // Level 5: broker recycles SwDevice once per session
    FallbackToPhysicalMirror = 6,  // Level 6 (auto): restore physical monitors, switch to mirror
    FailStream = 7,                // Level 6 (pinned): end stream with structured reason
};

const char* vdisplayRecoveryActionName(VDisplayRecoveryAction action) noexcept;

struct VDisplayRecoveryStep {
    VDisplayRecoveryAction action = VDisplayRecoveryAction::None;
    uint8_t level = 0U;
    bool disableZeroCopyBypass = false;
    bool restorePhysicalMonitorsFirst = false;
    bool bumpScreenEpoch = false;
};

// Pure 6-level stall recovery state machine for Windows SatelliteVDisplay.
class VDisplayRecoveryLadder {
  public:
    explicit VDisplayRecoveryLadder(DisplayStrategy configured = DisplayStrategy::Auto) noexcept
        : configured_(configured) {}

    void reset(DisplayStrategy configured) noexcept;

    // Resets transient stall escalation once healthy frames resume.
    void onFrameDelivered() noexcept;

    // Evaluates the 100 ms zero-copy bypass ceiling. Returns true if bypass
    // must be disabled immediately and switched to the 3-slot GPU pool.
    bool onBypassHoldMeasured(uint32_t holdUs) noexcept;

    // Evaluates owed duration (ms) and consecutive empty outputs while waiting
    // for an encoded frame from the driver.
    VDisplayRecoveryStep onStallProgress(uint32_t owedMs,
                                         uint32_t consecutiveEmptyOutputs) noexcept;

    // Called when the in-driver encoder crashes or wedges inside WUDFHost.
    VDisplayRecoveryStep onDriverEncoderWedge() noexcept;

    // Called when WUDFHost crashes or the virtual monitor unexpectedly departs.
    VDisplayRecoveryStep onHostDeviceDeparture() noexcept;

    bool bypassDisabled() const noexcept { return bypassDisabled_; }
    bool downgradedToVirtualCapture() const noexcept { return downgradedToVirtualCapture_; }
    uint32_t swDeviceRecyclesUsed() const noexcept { return swDeviceRecyclesUsed_; }
    uint8_t currentLevel() const noexcept { return level_; }

  private:
    VDisplayRecoveryStep terminalStep() noexcept;

    DisplayStrategy configured_ = DisplayStrategy::Auto;
    uint8_t level_ = 0U;
    bool bypassDisabled_ = false;
    bool downgradedToVirtualCapture_ = false;
    uint32_t swDeviceRecyclesUsed_ = 0U;
};

enum class BlankingConfirmState : uint8_t {
    Idle = 0,
    Pending = 1,
    Confirmed = 2,
    RolledBack = 3,
};

// 15-second confirmation rollback guard when the PC owner enables
// `screenBlankPhysicalMonitors`. If not confirmed at the PC before deadline,
// tick() transitions to RolledBack so physical monitors are restored immediately.
class BlankingConfirmGuard {
  public:
    explicit BlankingConfirmGuard(int64_t timeoutMs = BLANKING_CONFIRM_TIMEOUT_MS) noexcept
        : timeoutMs_(timeoutMs > 0 ? timeoutMs : BLANKING_CONFIRM_TIMEOUT_MS) {}

    void beginPending(int64_t nowMs) noexcept;
    bool confirm(int64_t nowMs) noexcept;
    void cancel() noexcept;
    // Returns true on the exact tick that triggers an automatic rollback.
    bool tick(int64_t nowMs) noexcept;

    BlankingConfirmState state() const noexcept { return state_; }
    bool pending() const noexcept { return state_ == BlankingConfirmState::Pending; }
    int64_t remainingMs(int64_t nowMs) const noexcept;
    int64_t deadlineMs() const noexcept { return deadlineMs_; }

  private:
    int64_t timeoutMs_ = BLANKING_CONFIRM_TIMEOUT_MS;
    BlankingConfirmState state_ = BlankingConfirmState::Idle;
    int64_t deadlineMs_ = 0;
};

} // namespace satellite::screen
