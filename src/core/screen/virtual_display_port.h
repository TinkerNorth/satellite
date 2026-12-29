// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure platform ports for virtual displays and physical display topology
// management (zero-black-screen restore & journal replay). Waves A2 (Windows
// SatelliteVDisplay + broker) and A3 (Linux compositors + macOS CGVirtualDisplay)
// implement these natively; NullVirtualDisplayPort and NullDisplayTopologyPort
// provide safe no-op defaults on platforms/tests without native implementations.
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/vdisplay_mode_policy.h"

#include <cstdint>
#include <string>
#include <vector>

namespace satellite::screen {

struct VirtualDisplayStartSpec {
    DisplayStrategy strategy = DisplayStrategy::Auto;
    VirtualDisplayMode mode;
    uint8_t clientIdentitySlot = 1U;
    uint32_t clientSerial = 1U;
    bool cursorSeparate = false;
};

struct VirtualDisplayState {
    bool active = false;
    VirtualDisplayDriverId driverId = VirtualDisplayDriverId::None;
    std::string displayId;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t refreshHz = 0U;
    bool hdr10 = false;
};

class IVirtualDisplayPort {
  public:
    virtual ~IVirtualDisplayPort() = default;

    virtual VirtualDisplayDriverInfo probeDriver() = 0;
    virtual VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                                    std::string& errorDetail) = 0;
    virtual void stopVirtualDisplay() = 0;
    virtual VirtualDisplayState currentState() const = 0;
};

class IDisplayTopologyPort {
  public:
    virtual ~IDisplayTopologyPort() = default;

    // Enumerates physical and virtual displays with both privacy-safe labels
    // and owner-visible friendly names.
    virtual std::vector<DisplayDescriptor> listDisplays() = 0;

    // Whether this OS supports crash-safe physical monitor blanking (true on
    // Windows and Linux; always false on macOS).
    virtual bool supportsBlankingPhysical() const noexcept = 0;

    // Blanks physical monitors ONLY after writing + fsync'ing the pre-change
    // topology journal and verifying a virtual display is live.
    virtual bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                                       std::string& errorDetail) = 0;

    // Multi-virtual-display blanking: preserves ALL listed active virtual displays
    // at non-overlapping positions while blanking only physical monitors.
    virtual bool blankPhysicalMonitorsList(const std::vector<std::string>& activeVirtualDisplayIds,
                                           std::string& errorDetail) {
        return blankPhysicalMonitors(
            activeVirtualDisplayIds.empty() ? std::string() : activeVirtualDisplayIds.front(),
            errorDetail);
    }

    // Immediately restores all physical monitors from the saved journal/state
    // and clears dirty journal flags. Safe to call repeatedly.
    virtual bool restorePhysicalMonitors(std::string& errorDetail) = 0;

    // Restores physical monitors while optionally preserving active virtual displays
    // (using SDC_TOPOLOGY_EXTEND on Windows when keepActiveVirtualDisplays is true).
    virtual bool restorePhysicalMonitorsEx(std::string& errorDetail,
                                           bool /*keepActiveVirtualDisplays*/) {
        return restorePhysicalMonitors(errorDetail);
    }

    // Checks for a dirty crash journal on startup and replays it immediately.
    virtual bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) = 0;

    virtual bool physicalMonitorsBlanked() const noexcept = 0;

    // Layer-1 physical blanking safeguard: records frames delivered by the active
    // virtual display so blankPhysicalMonitorsList() never blanks before Frame 1+.
    virtual void setVirtualFramesDelivered(uint64_t frames) noexcept { (void)frames; }
};

class NullVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    VirtualDisplayDriverInfo probeDriver() override { return {}; }
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec&,
                                            std::string& errorDetail) override {
        errorDetail = "virtual display port not implemented";
        return {};
    }
    void stopVirtualDisplay() override {}
    VirtualDisplayState currentState() const override { return {}; }
};

class NullDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    std::vector<DisplayDescriptor> listDisplays() override { return {}; }
    bool supportsBlankingPhysical() const noexcept override { return false; }
    bool blankPhysicalMonitors(const std::string&, std::string& errorDetail) override {
        errorDetail = "physical monitor blanking not supported";
        return false;
    }
    bool restorePhysicalMonitors(std::string&) override { return true; }
    bool recoverFromDirtyJournalOnStartup(std::string&) override { return true; }
    bool physicalMonitorsBlanked() const noexcept override { return false; }
};

} // namespace satellite::screen
