// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/display_strategy_policy.h"

namespace satellite::screen {

namespace {

StrategyReason evaluateWindowsInDriverReason(const DisplayStrategyProbe& probe) noexcept {
    if (probe.windowsBuild < WIN11_22H2_BUILD) return StrategyReason::VDisplayOsTooOld;
    if (!probe.satelliteVddInstalled) return StrategyReason::VDisplayNotInstalled;
    if (!probe.satelliteVddHealthy) return StrategyReason::VDisplayDriverError;
    if (!probe.satelliteVddInDriverEncode) return StrategyReason::NotSupported;
    return StrategyReason::None;
}

VirtualDisplayDriverId resolveVirtualCaptureDriver(const DisplayStrategyProbe& probe,
                                                   StrategyReason& outReason) noexcept {
    outReason = StrategyReason::None;
    switch (probe.platform) {
    case HostPlatform::Windows:
        if (probe.windowsBuild >= WIN11_22H2_BUILD && probe.satelliteVddInstalled &&
            probe.satelliteVddHealthy &&
            (probe.satelliteVddCaptureOnly || probe.satelliteVddInDriverEncode)) {
            return VirtualDisplayDriverId::Satellite;
        }
        if (probe.thirdPartyVddAvailable &&
            (probe.thirdPartyVddId == VirtualDisplayDriverId::SudoVda ||
             probe.thirdPartyVddId == VirtualDisplayDriverId::MttVdd)) {
            return probe.thirdPartyVddId;
        }
        if (probe.satelliteVddInstalled && !probe.satelliteVddHealthy) {
            outReason = StrategyReason::VDisplayDriverError;
        } else {
            outReason = StrategyReason::VDisplayNotInstalled;
        }
        return VirtualDisplayDriverId::None;

    case HostPlatform::Linux:
        if (probe.linuxVddAvailable && probe.linuxVddId != VirtualDisplayDriverId::None) {
            return probe.linuxVddId;
        }
        outReason = StrategyReason::VDisplayUnsupportedOnOs;
        return VirtualDisplayDriverId::None;

    case HostPlatform::MacOS:
        if (probe.macVddAvailable) return VirtualDisplayDriverId::CgVirtualDisplay;
        outReason = StrategyReason::VDisplayUnsupportedOnOs;
        return VirtualDisplayDriverId::None;
    }
    outReason = StrategyReason::NotOnThisSystem;
    return VirtualDisplayDriverId::None;
}

bool negotiateHdr10(const DisplayStrategyProbe& probe, const DisplayStrategyRequest& request,
                    bool failed) noexcept {
    if (failed) return false;
    if (request.hdrMode == HdrMode::Sdr) return false;
    return probe.hostDisplayHdr10 && probe.hostEncoderHdr10 && request.viewerSupportsHdr10;
}

} // namespace

const char* displayStrategyName(DisplayStrategy strategy) noexcept {
    switch (strategy) {
    case DisplayStrategy::Auto:
        return "auto";
    case DisplayStrategy::VirtualDriverEncode:
        return "virtual_driver_encode";
    case DisplayStrategy::VirtualCapture:
        return "virtual_capture";
    case DisplayStrategy::PhysicalMirror:
        return "physical_mirror";
    }
    return "auto";
}

std::optional<DisplayStrategy> parseDisplayStrategy(std::string_view text) noexcept {
    if (text == "auto") return DisplayStrategy::Auto;
    if (text == "virtual_driver_encode") return DisplayStrategy::VirtualDriverEncode;
    if (text == "virtual_capture") return DisplayStrategy::VirtualCapture;
    if (text == "physical_mirror") return DisplayStrategy::PhysicalMirror;
    return std::nullopt;
}

const char* refreshMultiplierName(RefreshMultiplier mult) noexcept {
    switch (mult) {
    case RefreshMultiplier::X1:
        return "1x";
    case RefreshMultiplier::X2:
        return "2x";
    case RefreshMultiplier::X4:
        return "4x";
    case RefreshMultiplier::Max:
        return "max";
    }
    return "2x";
}

std::optional<RefreshMultiplier> parseRefreshMultiplier(std::string_view text) noexcept {
    if (text == "1x") return RefreshMultiplier::X1;
    if (text == "2x") return RefreshMultiplier::X2;
    if (text == "4x") return RefreshMultiplier::X4;
    if (text == "max") return RefreshMultiplier::Max;
    return std::nullopt;
}

const char* hdrModeName(HdrMode mode) noexcept {
    switch (mode) {
    case HdrMode::Auto:
        return "auto";
    case HdrMode::Sdr:
        return "sdr";
    case HdrMode::Hdr10:
        return "hdr10";
    }
    return "auto";
}

std::optional<HdrMode> parseHdrMode(std::string_view text) noexcept {
    if (text == "auto") return HdrMode::Auto;
    if (text == "sdr") return HdrMode::Sdr;
    if (text == "hdr10") return HdrMode::Hdr10;
    return std::nullopt;
}

const char* soundStrategyName(SoundStrategy strategy) noexcept {
    switch (strategy) {
    case SoundStrategy::Auto:
        return "auto";
    case SoundStrategy::VirtualSink:
        return "virtual_sink";
    case SoundStrategy::LoopbackShared:
        return "loopback_shared";
    }
    return "auto";
}

std::optional<SoundStrategy> parseSoundStrategy(std::string_view text) noexcept {
    if (text == "auto") return SoundStrategy::Auto;
    if (text == "virtual_sink") return SoundStrategy::VirtualSink;
    if (text == "loopback_shared") return SoundStrategy::LoopbackShared;
    return std::nullopt;
}

const char* virtualDisplayDriverIdName(VirtualDisplayDriverId id) noexcept {
    switch (id) {
    case VirtualDisplayDriverId::None:
        return "none";
    case VirtualDisplayDriverId::Satellite:
        return "satellite";
    case VirtualDisplayDriverId::SudoVda:
        return "sudovda";
    case VirtualDisplayDriverId::MttVdd:
        return "mttvdd";
    case VirtualDisplayDriverId::KWin:
        return "kwin";
    case VirtualDisplayDriverId::Mutter:
        return "mutter";
    case VirtualDisplayDriverId::Hyprland:
        return "hyprland";
    case VirtualDisplayDriverId::Sway:
        return "sway";
    case VirtualDisplayDriverId::Gamescope:
        return "gamescope";
    case VirtualDisplayDriverId::CgVirtualDisplay:
        return "cgvirtualdisplay";
    }
    return "none";
}

const char* driverVersionStateName(DriverVersionState state) noexcept {
    switch (state) {
    case DriverVersionState::Unknown:
        return "unknown";
    case DriverVersionState::Current:
        return "current";
    case DriverVersionState::Outdated:
        return "outdated";
    case DriverVersionState::Newer:
        return "newer";
    case DriverVersionState::NotInstalled:
        return "notInstalled";
    case DriverVersionState::Unhealthy:
        return "unhealthy";
    }
    return "unknown";
}

const char* separateScreenReasonName(SeparateScreenReason reason) noexcept {
    switch (reason) {
    case SeparateScreenReason::None:
        return nullptr;
    case SeparateScreenReason::DriverNotInstalled:
        return "driver_not_installed";
    case SeparateScreenReason::DriverOutdated:
        return "driver_outdated";
    case SeparateScreenReason::DriverUnhealthy:
        return "driver_unhealthy";
    case SeparateScreenReason::LimitReached:
        return "limit_reached";
    case SeparateScreenReason::OsUnsupported:
        return "os_unsupported";
    case SeparateScreenReason::SingleDisplayOnly:
        return "single_display_only";
    }
    return nullptr;
}

const char* strategyReasonName(StrategyReason reason) noexcept {
    switch (reason) {
    case StrategyReason::None:
        return "";
    case StrategyReason::NotOnThisSystem:
        return "notOnThisSystem";
    case StrategyReason::VDisplayNotInstalled:
        return "vdisplayNotInstalled";
    case StrategyReason::VDisplayOsTooOld:
        return "vdisplayOsTooOld";
    case StrategyReason::VDisplayDriverError:
        return "vdisplayDriverError";
    case StrategyReason::VDisplayUnsupportedOnOs:
        return "vdisplayUnsupportedOnOs";
    case StrategyReason::NoDisplay:
        return "noDisplay";
    case StrategyReason::NoEncoder:
        return "noEncoder";
    case StrategyReason::SoundVirtualUnavailable:
        return "soundVirtualUnavailable";
    case StrategyReason::SoundUnavailable:
        return "soundUnavailable";
    case StrategyReason::NotSupported:
        return "notSupported";
    }
    return "";
}

DisplayStrategyDecision resolveDisplayStrategy(const DisplayStrategyProbe& probe,
                                               const DisplayStrategyRequest& request) noexcept {
    DisplayStrategyDecision out;
    out.configured = request.configured;

    // 1. Evaluate each concrete strategy option independently for UI/capabilities inventory.
    const bool inDriverSupported = probe.platform == HostPlatform::Windows;
    StrategyReason inDriverReason = StrategyReason::NotOnThisSystem;
    bool inDriverAvailable = false;
    if (inDriverSupported) {
        inDriverReason = evaluateWindowsInDriverReason(probe);
        inDriverAvailable = (inDriverReason == StrategyReason::None) && probe.encoderAvailable;
        if (inDriverReason == StrategyReason::None && !probe.encoderAvailable) {
            inDriverReason = StrategyReason::NoEncoder;
        }
    }

    StrategyReason vcapReason = StrategyReason::None;
    const VirtualDisplayDriverId vcapDriver = resolveVirtualCaptureDriver(probe, vcapReason);
    const bool vcapAvailable =
        (vcapDriver != VirtualDisplayDriverId::None) && probe.encoderAvailable;
    if (vcapDriver != VirtualDisplayDriverId::None && !probe.encoderAvailable) {
        vcapReason = StrategyReason::NoEncoder;
    }

    StrategyReason mirrorReason = StrategyReason::None;
    if (!probe.encoderAvailable) {
        mirrorReason = StrategyReason::NoEncoder;
    } else if (!probe.physicalDisplayAvailable) {
        mirrorReason = StrategyReason::NoDisplay;
    }
    const bool mirrorAvailable = (mirrorReason == StrategyReason::None);

    const bool anyAutoAvailable = inDriverAvailable || vcapAvailable || mirrorAvailable;
    const StrategyReason autoReason = anyAutoAvailable ? StrategyReason::None : mirrorReason;

    out.strategies[0] = {displayStrategyName(DisplayStrategy::Auto), true, anyAutoAvailable,
                         autoReason};
    out.strategies[1] = {displayStrategyName(DisplayStrategy::VirtualDriverEncode),
                         inDriverSupported, inDriverAvailable, inDriverReason};
    out.strategies[2] = {displayStrategyName(DisplayStrategy::VirtualCapture), true, vcapAvailable,
                         vcapReason};
    out.strategies[3] = {displayStrategyName(DisplayStrategy::PhysicalMirror), true,
                         mirrorAvailable, mirrorReason};

    // 2. Resolve the requested strategy deterministically (never silently downgrade an
    // explicitly pinned virtual_driver_encode or virtual_capture selection).
    switch (request.configured) {
    case DisplayStrategy::Auto:
        if (inDriverAvailable) {
            out.active = DisplayStrategy::VirtualDriverEncode;
            out.virtualDriverId = VirtualDisplayDriverId::Satellite;
        } else if (vcapAvailable) {
            out.active = DisplayStrategy::VirtualCapture;
            out.virtualDriverId = vcapDriver;
        } else if (mirrorAvailable) {
            out.active = DisplayStrategy::PhysicalMirror;
            out.virtualDriverId = VirtualDisplayDriverId::None;
        } else {
            out.active = DisplayStrategy::PhysicalMirror;
            out.failed = true;
            out.reason = autoReason;
        }
        break;

    case DisplayStrategy::VirtualDriverEncode:
        out.active = DisplayStrategy::VirtualDriverEncode;
        if (inDriverAvailable) {
            out.virtualDriverId = VirtualDisplayDriverId::Satellite;
        } else {
            out.failed = true;
            out.reason = inDriverReason;
        }
        break;

    case DisplayStrategy::VirtualCapture:
        out.active = DisplayStrategy::VirtualCapture;
        if (vcapAvailable) {
            out.virtualDriverId = vcapDriver;
        } else {
            out.failed = true;
            out.reason = vcapReason;
        }
        break;

    case DisplayStrategy::PhysicalMirror:
        out.active = DisplayStrategy::PhysicalMirror;
        if (!mirrorAvailable) {
            out.failed = true;
            out.reason = mirrorReason;
        }
        break;
    }

    out.useVirtualDisplay = !out.failed && isVirtualDisplayStrategy(out.active);
    out.matchClientModeActive = out.useVirtualDisplay && request.matchClientMode;
    out.hdr10Active = negotiateHdr10(probe, request, out.failed);
    const bool blankSupportedOnOs =
        probe.platform != HostPlatform::MacOS && probe.blankPhysicalSupported;
    out.blankPhysicalEligible =
        out.useVirtualDisplay && blankSupportedOnOs && request.blankPhysicalMonitors;
    return out;
}

SoundStrategyDecision resolveSoundStrategy(const SoundStrategyProbe& probe,
                                           SoundStrategy configured) noexcept {
    SoundStrategyDecision out;
    out.configured = configured;
    out.periodMs = probe.periodMs;

    const bool virtualUsable =
        probe.virtualSinkSupported && probe.virtualSinkAvailable && !probe.muteBreaksLoopback;
    const bool loopbackUsable = probe.loopbackSupported && probe.loopbackAvailable;
    const bool anyUsable = virtualUsable || loopbackUsable;

    const StrategyReason virtualReason =
        virtualUsable ? StrategyReason::None
                      : (probe.virtualSinkSupported ? StrategyReason::SoundVirtualUnavailable
                                                    : StrategyReason::NotOnThisSystem);
    const StrategyReason loopbackReason =
        loopbackUsable ? StrategyReason::None
                       : (probe.loopbackSupported ? StrategyReason::SoundUnavailable
                                                  : StrategyReason::NotOnThisSystem);
    const StrategyReason autoReason = anyUsable ? StrategyReason::None : loopbackReason;

    out.strategies[0] = {soundStrategyName(SoundStrategy::Auto),
                         probe.virtualSinkSupported || probe.loopbackSupported, anyUsable,
                         autoReason};
    out.strategies[1] = {soundStrategyName(SoundStrategy::VirtualSink), probe.virtualSinkSupported,
                         virtualUsable, virtualReason};
    out.strategies[2] = {soundStrategyName(SoundStrategy::LoopbackShared), probe.loopbackSupported,
                         loopbackUsable, loopbackReason};

    switch (configured) {
    case SoundStrategy::Auto:
        if (virtualUsable) {
            out.active = SoundStrategy::VirtualSink;
            out.muteLocalSpeakers = true;
        } else if (loopbackUsable) {
            out.active = SoundStrategy::LoopbackShared;
            out.fallbackFromMuteGuard = probe.muteBreaksLoopback;
        } else {
            out.active = SoundStrategy::LoopbackShared;
            out.failed = true;
            out.reason = autoReason;
        }
        break;

    case SoundStrategy::VirtualSink:
        if (virtualUsable) {
            out.active = SoundStrategy::VirtualSink;
            out.muteLocalSpeakers = true;
        } else if (probe.muteBreaksLoopback && loopbackUsable) {
            // Verified loopback guard: fall back cleanly to loopback_shared rather than
            // transmitting silence when the host audio driver zeroes loopback on mute.
            out.active = SoundStrategy::LoopbackShared;
            out.fallbackFromMuteGuard = true;
        } else {
            out.active = SoundStrategy::VirtualSink;
            out.failed = true;
            out.reason = virtualReason;
        }
        break;

    case SoundStrategy::LoopbackShared:
        out.active = SoundStrategy::LoopbackShared;
        if (!loopbackUsable) {
            out.failed = true;
            out.reason = loopbackReason;
        }
        break;
    }

    return out;
}

bool canBlankPhysicalMonitors(bool blankRequested, bool blankSupported, bool usingVirtualDisplay,
                              bool virtualDisplayLive, uint64_t virtualFramesDelivered) noexcept {
    return blankRequested && blankSupported && usingVirtualDisplay && virtualDisplayLive &&
           virtualFramesDelivered >= 1ULL;
}

} // namespace satellite::screen
