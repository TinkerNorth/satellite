// SPDX-License-Identifier: LGPL-3.0-or-later

// Detection and safe public-Win32-API mode management for already-installed
// signed third-party virtual display drivers (SudoVDA, MttVDD / Virtual Display
// Driver, Parsec VDD) when SatelliteVDisplay is not installed. Clean-room:
// uses only public Win32 DisplayConfig / EnumDisplayDevices / ChangeDisplaySettingsEx
// and read-only PnP enumeration. Pure classifiers compile on every OS in CI.
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/screen/virtual_display_port.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace satellite::screen::win {

struct ThirdPartyVddCandidate {
    VirtualDisplayDriverId id = VirtualDisplayDriverId::None;
    std::string driverName;
    std::string deviceId; // PnP instance or GDI device name
    std::string displayId;
    bool activeOnDesktop = false;
    bool hdr10Supported = false;
    uint32_t maxRefreshHz = 240U;
};

// Pure classifier matching display device strings / PnP hardware IDs against
// known signed third-party VDDs (SudoVDA, MttVDD, Parsec VDD).
VirtualDisplayDriverId classifyThirdPartyVdd(std::string_view deviceNameOrHardwareId) noexcept;

// Selects the highest-priority detected third-party VDD (prefers active desktop
// SudoVDA > active MttVDD/Parsec > installed SudoVDA > installed MttVDD).
ThirdPartyVddCandidate pickBestThirdPartyVdd(const std::vector<ThirdPartyVddCandidate>& candidates);

#ifdef _WIN32

class ThirdPartyVddManager {
  public:
    ThirdPartyVddManager() noexcept = default;
    ~ThirdPartyVddManager();
    ThirdPartyVddManager(const ThirdPartyVddManager&) = delete;
    ThirdPartyVddManager& operator=(const ThirdPartyVddManager&) = delete;

    // Probes active displays and Display class PnP devices for signed SudoVDA,
    // MttVDD, or Parsec VDD installations.
    VirtualDisplayDriverInfo probeDriver();

    // Activates / configures the detected third-party virtual display to match
    // `spec.mode` via ChangeDisplaySettingsExW, saving the prior DEVMODEW so
    // stop() restores it cleanly.
    VirtualDisplayState start(const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    void stop() noexcept;

    VirtualDisplayState currentState() const { return state_; }
    const std::wstring& activeGdiDeviceName() const noexcept { return activeGdiName_; }

  private:
    std::vector<ThirdPartyVddCandidate> scanCandidates() const;

    VirtualDisplayState state_{};
    std::wstring activeGdiName_;
    DEVMODEW savedMode_{};
    bool hasSavedMode_ = false;
};

#endif

} // namespace satellite::screen::win
