// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure virtual display mode negotiation, refresh-multiplier ceiling policy,
// pre-24H2 Windows horizontal-scan clamping, macOS WindowServer refresh snapping,
// and per-client stable monitor identity hashing. Zero OS headers.
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/sha256_provider.h"

#include <cstdint>
#include <string_view>

namespace satellite::screen {

inline constexpr uint32_t VDISPLAY_MIN_WIDTH = 640U;
inline constexpr uint32_t VDISPLAY_MIN_HEIGHT = 360U;
inline constexpr uint32_t VDISPLAY_FALLBACK_WIDTH = 1920U;
inline constexpr uint32_t VDISPLAY_FALLBACK_HEIGHT = 1080U;
inline constexpr uint32_t VDISPLAY_FALLBACK_FPS = 60U;
inline constexpr uint32_t VDISPLAY_WIN24H2_MAX_HZ = 1000U;
inline constexpr uint32_t VDISPLAY_WIN22H2_MAX_HZ = 900U;
inline constexpr uint32_t VDISPLAY_LINUX_HIGH_HZ = 500U;
inline constexpr uint32_t VDISPLAY_LINUX_MUTTER_HZ = 240U;
inline constexpr uint32_t VDISPLAY_LINUX_KWIN_LEGACY_HZ = 60U;
inline constexpr uint32_t VDISPLAY_MAC_DEFAULT_MAX_HZ = 120U;
inline constexpr uint32_t VDISPLAY_IDENTITY_SLOTS = 15U;

struct VirtualDisplayModeRequest {
    HostPlatform platform = HostPlatform::Windows;
    VirtualDisplayDriverId driverId = VirtualDisplayDriverId::Satellite;
    uint32_t windowsBuild = 0U;
    uint32_t kwinVersionMajor = 0U;
    uint32_t kwinVersionMinor = 0U;
    uint32_t macMaxRefreshHz = VDISPLAY_MAC_DEFAULT_MAX_HZ;

    uint32_t viewerDisplayWidth = 0U;
    uint32_t viewerDisplayHeight = 0U;
    uint32_t viewerDisplayRefreshHz = 0U;

    uint32_t viewerCodecMaxWidth = 0U;
    uint32_t viewerCodecMaxHeight = 0U;
    uint32_t viewerCodecMaxFps = 0U;

    uint32_t hostEncoderMaxWidth = 3840U;
    uint32_t hostEncoderMaxHeight = 2160U;
    uint32_t hostEncoderMaxFps = 240U;

    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    bool hdr10Requested = false;
    bool hdr10Supported = false;
};

struct VirtualDisplayMode {
    uint32_t width = VDISPLAY_FALLBACK_WIDTH;
    uint32_t height = VDISPLAY_FALLBACK_HEIGHT;
    // Wire transmission cadence (paced strictly at <= streamFps).
    uint32_t streamFps = VDISPLAY_FALLBACK_FPS;
    // Virtual display composition refresh rate (>= streamFps when multiplier > 1x).
    uint32_t virtualRefreshHz = VDISPLAY_FALLBACK_FPS;
    uint32_t ceilingHz = VDISPLAY_FALLBACK_FPS;
    bool hdr10 = false;
    uint8_t bitsPerComponent = 8U;
    bool usedFallbackMode = false;
    bool operator==(const VirtualDisplayMode&) const = default;
};

// Computes the OS/driver composition refresh ceiling for `height`.
uint32_t
computeVirtualRefreshCeilingHz(HostPlatform platform, VirtualDisplayDriverId driverId,
                               uint32_t height, uint32_t windowsBuild = 0U, uint32_t kwinMajor = 0U,
                               uint32_t kwinMinor = 0U,
                               uint32_t macMaxRefreshHz = VDISPLAY_MAC_DEFAULT_MAX_HZ) noexcept;

// Snaps a target refresh rate to macOS WindowServer's discrete supported rates
// ({60, 120, 144, 240}) without exceeding `ceilingHz`.
uint32_t snapMacRefreshHz(uint32_t targetHz, uint32_t ceilingHz) noexcept;

// Computes the negotiated virtual display mode with even dimensions, aspect
// preservation, refresh-multiplier clamping, 10-bit PQ flag, and safe fallback.
VirtualDisplayMode computeVirtualDisplayMode(const VirtualDisplayModeRequest& req) noexcept;

// Stable per-client monitor identity slot in [1, 15], derived from
// SHA-256(machineId || '\0' || viewerDeviceId).
uint8_t deriveClientIdentitySlot(std::string_view machineId, std::string_view viewerDeviceId,
                                 Sha256ChunksFn sha256 = nullptr) noexcept;

// Stable 32-bit serial number derived from SHA-256(machineId || '\0' || viewerDeviceId).
// Used for macOS CGVirtualDisplayDescriptor.serialNum and synthetic EDID identity.
uint32_t deriveClientDisplaySerial(std::string_view machineId, std::string_view viewerDeviceId,
                                   Sha256ChunksFn sha256 = nullptr) noexcept;

// Windows SatelliteVDisplay synthetic EDID 32-bit serial (0x53415400 | slot)
// and 16-bit product ID (0x5600 | slot).
constexpr uint32_t vdisplayEdidSerial(uint8_t slot) noexcept {
    return 0x53415400U | (static_cast<uint32_t>(slot) & 0xFFU);
}

constexpr uint16_t vdisplayEdidProductId(uint8_t slot) noexcept {
    return static_cast<uint16_t>(0x5600U | (static_cast<uint32_t>(slot) & 0xFFU));
}

} // namespace satellite::screen
