// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure display and sound strategy resolution for D-95: deterministic selection
// across auto, virtual_driver_encode, virtual_capture, and physical_mirror,
// refresh multipliers, HDR10 negotiation, physical blanking eligibility, and
// sound strategy selection. Runs on every CI platform with zero OS headers.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::screen {

inline constexpr uint32_t WIN11_22H2_BUILD = 22621U;
inline constexpr uint32_t WIN11_24H2_BUILD = 26100U;

enum class HostPlatform : uint8_t {
    Windows,
    Linux,
    MacOS,
};

enum class DisplayStrategy : uint8_t {
    Auto = 0,
    VirtualDriverEncode = 1,
    VirtualCapture = 2,
    PhysicalMirror = 3,
};

enum class RefreshMultiplier : uint8_t {
    X1 = 0,
    X2 = 1,
    X4 = 2,
    Max = 3,
};

enum class HdrMode : uint8_t {
    Auto = 0,
    Sdr = 1,
    Hdr10 = 2,
};

enum class SoundStrategy : uint8_t {
    Auto = 0,
    VirtualSink = 1,
    LoopbackShared = 2,
};

enum class VirtualDisplayDriverId : uint8_t {
    None = 0,
    Satellite = 1,
    SudoVda = 2,
    MttVdd = 3,
    KWin = 4,
    Mutter = 5,
    Hyprland = 6,
    Sway = 7,
    Gamescope = 8,
    CgVirtualDisplay = 9,
};

enum class DriverVersionState : uint8_t {
    Unknown = 0,
    Current = 1,
    Outdated = 2,
    Newer = 3,
    NotInstalled = 4,
    Unhealthy = 5,
};

enum class SeparateScreenReason : uint8_t {
    None = 0,
    DriverNotInstalled = 1,
    DriverOutdated = 2,
    DriverUnhealthy = 3,
    LimitReached = 4,
    OsUnsupported = 5,
    SingleDisplayOnly = 6,
};

enum class StrategyReason : uint8_t {
    None = 0,
    NotOnThisSystem = 1,
    VDisplayNotInstalled = 2,
    VDisplayOsTooOld = 3,
    VDisplayDriverError = 4,
    VDisplayUnsupportedOnOs = 5,
    NoDisplay = 6,
    NoEncoder = 7,
    SoundVirtualUnavailable = 8,
    SoundUnavailable = 9,
    NotSupported = 10,
};

const char* displayStrategyName(DisplayStrategy strategy) noexcept;
std::optional<DisplayStrategy> parseDisplayStrategy(std::string_view text) noexcept;
constexpr bool isVirtualDisplayStrategy(DisplayStrategy strategy) noexcept {
    return strategy == DisplayStrategy::VirtualDriverEncode ||
           strategy == DisplayStrategy::VirtualCapture;
}

const char* refreshMultiplierName(RefreshMultiplier mult) noexcept;
std::optional<RefreshMultiplier> parseRefreshMultiplier(std::string_view text) noexcept;

const char* hdrModeName(HdrMode mode) noexcept;
std::optional<HdrMode> parseHdrMode(std::string_view text) noexcept;

const char* soundStrategyName(SoundStrategy strategy) noexcept;
std::optional<SoundStrategy> parseSoundStrategy(std::string_view text) noexcept;

const char* virtualDisplayDriverIdName(VirtualDisplayDriverId id) noexcept;
const char* driverVersionStateName(DriverVersionState state) noexcept;
const char* separateScreenReasonName(SeparateScreenReason reason) noexcept;
const char* strategyReasonName(StrategyReason reason) noexcept;

struct StrategyOptionStatus {
    const char* id = "";
    bool supported = false;
    bool available = false;
    StrategyReason reason = StrategyReason::None;
    bool operator==(const StrategyOptionStatus&) const = default;
};

struct VirtualDisplayDriverInfo {
    VirtualDisplayDriverId id = VirtualDisplayDriverId::None;
    bool installed = false;
    std::string version;
    std::string bundledVersion;
    DriverVersionState versionState = DriverVersionState::Unknown;
    bool inDriverEncode = false;
    uint32_t maxRefreshHz = 0U;
    uint32_t maxDisplays = 0U;
    bool operator==(const VirtualDisplayDriverInfo&) const = default;
};

struct DisplayDescriptor {
    std::string id;
    // Privacy-safe generic label ("Display 1", "Display 2") for /api/server/capabilities.
    std::string label;
    // Owner-visible OS name (for loopback 9877 only; never exposed to unauthenticated clients
    // or diagnostics bundles).
    std::string friendlyName;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t refreshHz = 60U;
    bool hdr10 = false;
    bool primary = false;
    bool isVirtual = false;
    bool operator==(const DisplayDescriptor&) const = default;
};

struct DisplayStrategyProbe {
    HostPlatform platform = HostPlatform::Windows;
    uint32_t windowsBuild = 0U;

    bool satelliteVddInstalled = false;
    bool satelliteVddHealthy = false;
    bool satelliteVddInDriverEncode = false;
    bool satelliteVddCaptureOnly = false;

    VirtualDisplayDriverId thirdPartyVddId = VirtualDisplayDriverId::None;
    bool thirdPartyVddAvailable = false;

    VirtualDisplayDriverId linuxVddId = VirtualDisplayDriverId::None;
    bool linuxVddAvailable = false;

    bool macVddAvailable = false;

    bool physicalDisplayAvailable = false;
    bool encoderAvailable = false;
    bool hostDisplayHdr10 = false;
    bool hostEncoderHdr10 = false;
    bool blankPhysicalSupported = false;
};

struct DisplayStrategyRequest {
    DisplayStrategy configured = DisplayStrategy::Auto;
    bool matchClientMode = true;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    bool blankPhysicalMonitors = false;
    HdrMode hdrMode = HdrMode::Auto;
    bool viewerSupportsHdr10 = false;
};

struct DisplayStrategyDecision {
    DisplayStrategy configured = DisplayStrategy::Auto;
    DisplayStrategy active = DisplayStrategy::PhysicalMirror;
    bool failed = false;
    StrategyReason reason = StrategyReason::None;
    VirtualDisplayDriverId virtualDriverId = VirtualDisplayDriverId::None;
    bool useVirtualDisplay = false;
    bool matchClientModeActive = false;
    bool hdr10Active = false;
    bool blankPhysicalEligible = false;
    std::array<StrategyOptionStatus, 4> strategies{};
};

struct SoundStrategyProbe {
    HostPlatform platform = HostPlatform::Windows;
    bool virtualSinkSupported = false;
    bool virtualSinkAvailable = false;
    bool loopbackSupported = false;
    bool loopbackAvailable = false;
    bool muteBreaksLoopback = false;
    double periodMs = 5.0;
};

struct SoundStrategyDecision {
    SoundStrategy configured = SoundStrategy::Auto;
    SoundStrategy active = SoundStrategy::LoopbackShared;
    bool failed = false;
    StrategyReason reason = StrategyReason::None;
    bool muteLocalSpeakers = false;
    bool fallbackFromMuteGuard = false;
    double periodMs = 5.0;
    std::array<StrategyOptionStatus, 3> strategies{};
};

DisplayStrategyDecision resolveDisplayStrategy(const DisplayStrategyProbe& probe,
                                               const DisplayStrategyRequest& request) noexcept;

SoundStrategyDecision resolveSoundStrategy(const SoundStrategyProbe& probe,
                                           SoundStrategy configured) noexcept;

// Layer 1 zero-lockout invariant: physical monitors are NEVER eligible for
// blanking unless a virtual display is active, attached, and has already
// produced at least one composed frame.
bool canBlankPhysicalMonitors(bool blankRequested, bool blankSupported, bool usingVirtualDisplay,
                              bool virtualDisplayLive, uint64_t virtualFramesDelivered) noexcept;

} // namespace satellite::screen
