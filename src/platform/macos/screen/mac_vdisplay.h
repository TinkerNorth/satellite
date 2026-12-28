// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS runtime-probed CGVirtualDisplay port (IVirtualDisplayPort).
// Zero private framework linkage and zero private headers: resolves
// CGVirtualDisplay / CGVirtualDisplayDescriptor / CGVirtualDisplaySettings /
// CGVirtualDisplayMode exclusively via NSClassFromString and verifies every
// selector via instancesRespondToSelector:, invoking through ARC-safe
// Objective-C protocols. Gracefully reports unavailable when absent or on
// macOS < 15 so `auto` falls back cleanly to physical_mirror.
#pragma once

#include "core/screen/mac_vdisplay_policy.h"
#include "core/screen/virtual_display_port.h"

#include <cstdint>
#include <memory>
#include <string>

namespace satellite::screen {

// Returns the host macOS version via NSProcessInfo.
MacOsVersion currentMacOsVersion() noexcept;

// True on Apple Silicon Macs (arm64).
bool isAppleSiliconMac() noexcept;

// Probes CGVirtualDisplay runtime classes and required selectors without
// allocating or attaching any display.
MacVirtualDisplayProbe probeMacVirtualDisplayRuntime(bool hevcMain10HardwareAvailable = false);

// Privacy-safe opaque display ID (`disp:<8-hex>`) derived from CGDirectDisplayID.
std::string formatMacDisplayId(uint32_t displayId);

class MacVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    MacVirtualDisplayPort();
    ~MacVirtualDisplayPort() override;
    MacVirtualDisplayPort(const MacVirtualDisplayPort&) = delete;
    MacVirtualDisplayPort& operator=(const MacVirtualDisplayPort&) = delete;

    VirtualDisplayDriverInfo probeDriver() override;
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override;
    // Updates the mounted CGVirtualDisplay mode in place via applySettings: without
    // unplugging the display. Returns false if inactive or outside descriptor max bounds.
    bool updateVirtualDisplayMode(const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    void stopVirtualDisplay() override;
    VirtualDisplayState currentState() const override;

    // Lock-free reader for the currently active CGDirectDisplayID (0 if inactive).
    uint32_t activeDisplayId() const noexcept;

    // Returns true when `displayId` is our own active virtual display.
    bool isOwnVirtualDisplay(uint32_t displayId) const noexcept;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace satellite::screen
