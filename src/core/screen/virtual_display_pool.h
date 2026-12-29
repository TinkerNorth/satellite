// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure multi-display virtual display pool port supporting concurrent displays
// (default 4, ceiling 8 via SatelliteDisplay Protocol 1.2 on Windows, multi-
// output compositors on Linux, and multi-CGVirtualDisplay on macOS).
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/screen/virtual_display_port.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

using VirtualDisplayHandle = uint64_t;
inline constexpr VirtualDisplayHandle INVALID_VIRTUAL_DISPLAY_HANDLE = 0ULL;

struct VirtualDisplayAcquireSpec {
    VirtualDisplayMode mode;
    uint64_t stableDisplayId = 0ULL;
    uint8_t clientIdentitySlot = 1U;
    std::string label; // <= 12 printable ASCII chars for EDID name
    bool hdr10 = false;
    bool wideColor = false;
    bool cursorSeparate = false;
};

struct VirtualDisplayHandleInfo {
    VirtualDisplayHandle handle = INVALID_VIRTUAL_DISPLAY_HANDLE;
    VirtualDisplayDriverId driverId = VirtualDisplayDriverId::None;
    std::string displayId; // OS-enumerated opaque "disp:<8-hex>" once active
    uint64_t stableDisplayId = 0ULL;
    uint32_t adapterLuidLow = 0U;
    int32_t adapterLuidHigh = 0;
    uint32_t targetId = 0U;
    uint32_t connectorIndex = 0U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t refreshHz = 60U;
    bool hdr10 = false;
    bool active = false;
};

class IVirtualDisplayPool {
  public:
    virtual ~IVirtualDisplayPool() = default;

    virtual VirtualDisplayDriverInfo probeDriver() = 0;
    virtual uint32_t maxDisplays() const noexcept = 0;

    // Creates or reuses a virtual display in the pool. Returns INVALID on error.
    virtual VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec& spec,
                                         VirtualDisplayHandleInfo& outInfo,
                                         std::string& errorDetail) = 0;

    // Updates an active virtual display's mode in place when supported.
    virtual bool updateMode(VirtualDisplayHandle handle, const VirtualDisplayAcquireSpec& spec,
                            VirtualDisplayHandleInfo& outInfo, std::string& errorDetail) = 0;

    // Departs a single virtual display. Caller MUST restore physical monitors
    // BEFORE departing the last active virtual display when blanking is active.
    virtual void release(VirtualDisplayHandle handle) = 0;

    virtual std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle handle) const = 0;
    virtual std::vector<VirtualDisplayHandleInfo> activeDisplays() const = 0;
};

class NullVirtualDisplayPool final : public IVirtualDisplayPool {
  public:
    VirtualDisplayDriverInfo probeDriver() override { return {}; }
    uint32_t maxDisplays() const noexcept override { return 0U; }
    VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec&, VirtualDisplayHandleInfo&,
                                 std::string& errorDetail) override {
        errorDetail = "virtual display pool not available on this platform";
        return INVALID_VIRTUAL_DISPLAY_HANDLE;
    }
    bool updateMode(VirtualDisplayHandle, const VirtualDisplayAcquireSpec&,
                    VirtualDisplayHandleInfo&, std::string& errorDetail) override {
        errorDetail = "virtual display pool not available on this platform";
        return false;
    }
    void release(VirtualDisplayHandle) override {}
    std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle) const override {
        return std::nullopt;
    }
    std::vector<VirtualDisplayHandleInfo> activeDisplays() const override { return {}; }
};

} // namespace satellite::screen
