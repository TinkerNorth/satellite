// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/host_capability_resolver.h"

#include <algorithm>

namespace satellite::screen {

void recomputeStrategyDecisions(const CapabilityResolverInputs& in,
                                DisplayStrategyDecision& displayOut,
                                SoundStrategyDecision& soundOut) {
    DisplayStrategyProbe dprobe;
    dprobe.platform = in.platform;
    dprobe.windowsBuild = in.windowsBuild;
    if (in.virtualDisplayDriver.id == VirtualDisplayDriverId::Satellite) {
        dprobe.satelliteVddInstalled = in.virtualDisplayDriver.installed;
        dprobe.satelliteVddHealthy =
            in.virtualDisplayDriver.installed &&
            in.virtualDisplayDriver.versionState != DriverVersionState::Unhealthy &&
            in.virtualDisplayDriver.versionState != DriverVersionState::Outdated;
        dprobe.satelliteVddInDriverEncode = in.virtualDisplayDriver.inDriverEncode;
        dprobe.satelliteVddCaptureOnly = in.virtualDisplayDriver.installed;
    } else if (in.virtualDisplayDriver.id == VirtualDisplayDriverId::SudoVda ||
               in.virtualDisplayDriver.id == VirtualDisplayDriverId::MttVdd) {
        dprobe.thirdPartyVddId = in.virtualDisplayDriver.id;
        dprobe.thirdPartyVddAvailable = in.virtualDisplayDriver.installed;
    } else if (in.virtualDisplayDriver.id == VirtualDisplayDriverId::KWin ||
               in.virtualDisplayDriver.id == VirtualDisplayDriverId::Mutter ||
               in.virtualDisplayDriver.id == VirtualDisplayDriverId::Hyprland ||
               in.virtualDisplayDriver.id == VirtualDisplayDriverId::Sway ||
               in.virtualDisplayDriver.id == VirtualDisplayDriverId::Gamescope) {
        dprobe.linuxVddId = in.virtualDisplayDriver.id;
        dprobe.linuxVddAvailable = in.virtualDisplayDriver.installed;
    } else if (in.virtualDisplayDriver.id == VirtualDisplayDriverId::CgVirtualDisplay) {
        dprobe.macVddAvailable = in.virtualDisplayDriver.installed;
    }

    dprobe.physicalDisplayAvailable = in.pictureReason != PictureReason::NoDisplay &&
                                      in.pictureReason != PictureReason::NotOnThisSystem;
    dprobe.encoderAvailable =
        (in.rawHostScreen.encoderCount != 0U || in.hostScreen.encoderCount != 0U) &&
        in.pictureReason != PictureReason::NoEncoder &&
        in.pictureReason != PictureReason::NotOnThisSystem;
    dprobe.hostDisplayHdr10 = in.hdr10Supported;
    dprobe.hostEncoderHdr10 = in.hdr10Supported;
    dprobe.blankPhysicalSupported = in.blankPhysicalSupported;

    DisplayStrategyRequest dreq;
    dreq.configured = in.configuredDisplayStrategy;
    dreq.matchClientMode = in.configuredMatchClientMode;
    dreq.refreshMultiplier = in.configuredRefreshMultiplier;
    dreq.blankPhysicalMonitors = in.configuredBlankPhysicalMonitors;
    dreq.hdrMode = in.configuredHdrMode;
    dreq.viewerSupportsHdr10 = in.hdr10Supported;
    displayOut = resolveDisplayStrategy(dprobe, dreq);

    SoundStrategyProbe sprobe;
    sprobe.platform = in.platform;
    const bool sndSupported = faultOf(in.soundReason) != MediaFault::NotSupported;
    const bool sndAvailable =
        in.soundReason == SoundReason::None && in.soundFailure == SoundReason::None;
    sprobe.virtualSinkSupported = in.soundVirtualSinkSupported;
    sprobe.virtualSinkAvailable = in.soundVirtualSinkAvailable && sndAvailable;
    sprobe.loopbackSupported = sndSupported;
    sprobe.loopbackAvailable = sndAvailable;
    sprobe.muteBreaksLoopback = in.soundMuteBreaksLoopback;
    sprobe.periodMs = in.soundPeriodMs;
    soundOut = resolveSoundStrategy(sprobe, in.configuredSoundStrategy);
}

DisplayStrategy effectiveDisplayStrategyFor(const CapabilityResolverInputs& in,
                                            std::optional<DisplayStrategyPreference> pref) {
    DisplayStrategyDecision liveDisplay{};
    SoundStrategyDecision liveSound{};
    recomputeStrategyDecisions(in, liveDisplay, liveSound);
    if (in.configuredDisplayStrategy != DisplayStrategy::Auto || !pref ||
        *pref == DisplayStrategyPreference::Auto) {
        return liveDisplay.active;
    }
    if (*pref == DisplayStrategyPreference::Physical) {
        const bool physicalOk = in.pictureReason != PictureReason::NoDisplay &&
                                in.pictureReason != PictureReason::NotOnThisSystem &&
                                in.physicalScreenWidth >= 2U && in.physicalScreenHeight >= 2U;
        return physicalOk ? DisplayStrategy::PhysicalMirror : liveDisplay.active;
    }
    if (*pref == DisplayStrategyPreference::Virtual) {
        if (isVirtualDisplayStrategy(liveDisplay.active)) { return liveDisplay.active; }
        if (in.virtualDisplayDriver.installed &&
            in.virtualDisplayDriver.id != VirtualDisplayDriverId::None) {
            return in.virtualDisplayDriver.inDriverEncode ? DisplayStrategy::VirtualDriverEncode
                                                          : DisplayStrategy::VirtualCapture;
        }
    }
    return liveDisplay.active;
}

SoundStrategy effectiveSoundStrategyFor(const CapabilityResolverInputs& in,
                                        std::optional<SoundStrategy> pref) {
    DisplayStrategyDecision liveDisplay{};
    SoundStrategyDecision liveSound{};
    recomputeStrategyDecisions(in, liveDisplay, liveSound);
    if (in.configuredSoundStrategy != SoundStrategy::Auto || !pref ||
        *pref == SoundStrategy::Auto) {
        return liveSound.active;
    }
    if (*pref == SoundStrategy::LoopbackShared) { return SoundStrategy::LoopbackShared; }
    if (*pref == SoundStrategy::VirtualSink) {
        const bool sndAvailable =
            in.soundReason == SoundReason::None && in.soundFailure == SoundReason::None;
        if (in.soundVirtualSinkSupported && in.soundVirtualSinkAvailable && sndAvailable) {
            return SoundStrategy::VirtualSink;
        }
    }
    return liveSound.active;
}

HostScreen effectiveHostScreenFor(const CapabilityResolverInputs& in,
                                  DisplayStrategy activeStrategy) {
    HostScreen out = in.rawHostScreen;
    out.hdr10 = in.hdr10Supported;
    out.hdrMode = in.configuredHdrMode;
    out.displayMode = activeStrategy;
    const bool virtualActive = isVirtualDisplayStrategy(activeStrategy);
    const bool matchClient = virtualActive && in.configuredMatchClientMode;
    out.matchClientMode = matchClient;
    if (matchClient) {
        uint32_t encMaxW = 0U;
        uint32_t encMaxH = 0U;
        const size_t encCount = std::min<size_t>(out.encoderCount, out.encoders.size());
        for (size_t i = 0U; i < encCount; ++i) {
            encMaxW = std::max(encMaxW, out.encoders[i].maxWidth);
            encMaxH = std::max(encMaxH, out.encoders[i].maxHeight);
        }
        const uint32_t maxVirtualW =
            encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : uint32_t{7680U};
        const uint32_t maxVirtualH =
            encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U) : uint32_t{4320U};
        out.width = std::max(out.width, maxVirtualW);
        out.height = std::max(out.height, maxVirtualH);
        out.width -= out.width % 2U;
        out.height -= out.height % 2U;
        const uint32_t vddMaxHz =
            in.virtualDisplayDriver.maxRefreshHz > 0U ? in.virtualDisplayDriver.maxRefreshHz : 240U;
        out.virtualRefreshHz = vddMaxHz;
        out.refreshHz = std::max(out.refreshHz, vddMaxHz);
    } else if (virtualActive && in.virtualDisplayDriver.maxRefreshHz > 0U) {
        out.virtualRefreshHz = in.virtualDisplayDriver.maxRefreshHz;
        out.refreshHz = std::max(out.refreshHz, in.virtualDisplayDriver.maxRefreshHz);
    } else {
        out.virtualRefreshHz = out.refreshHz;
    }
    return out;
}

HostCapabilitiesState buildHostCapabilitiesState(const CapabilityResolverInputs& in,
                                                 const DisplayStrategyDecision& displayDecision,
                                                 const SoundStrategyDecision& soundDecision,
                                                 const HostCapabilitiesState& previous) {
    HostCapabilitiesState caps = previous;
    caps.platform = in.platform;
    caps.windowsBuild = in.windowsBuild;
    caps.configuredDisplayStrategy = in.configuredDisplayStrategy;
    caps.matchClientMode = in.configuredMatchClientMode;
    caps.refreshMultiplier = in.configuredRefreshMultiplier;
    caps.hdrMode = in.configuredHdrMode;
    caps.blankPhysicalMonitors = in.configuredBlankPhysicalMonitors;
    caps.rawHostScreen = in.rawHostScreen;
    caps.physicalEnvelope = effectiveHostScreenFor(in, DisplayStrategy::PhysicalMirror);
    const DisplayStrategy virtStrat = in.virtualDisplayDriver.inDriverEncode
                                          ? DisplayStrategy::VirtualDriverEncode
                                          : DisplayStrategy::VirtualCapture;
    caps.virtualEnvelope = effectiveHostScreenFor(in, virtStrat);
    caps.virtualDisplayDriver = in.virtualDisplayDriver;
    caps.virtualDisplayPoolReady =
        in.virtualDisplayDriver.installed &&
        in.virtualDisplayDriver.versionState != DriverVersionState::Outdated &&
        in.virtualDisplayDriver.versionState != DriverVersionState::Unhealthy;
    if (in.hasVirtualDisplayPool) {
        caps.maxVirtualDisplays = in.poolMaxVirtualDisplays;
    } else if (in.virtualDisplayDriver.maxDisplays > 0U) {
        caps.maxVirtualDisplays = in.virtualDisplayDriver.maxDisplays;
    }
    caps.hostSoundAvailable =
        faultOf(in.soundReason) == MediaFault::None && in.soundFailure == SoundReason::None;
    caps.configuredSoundStrategy = in.configuredSoundStrategy;
    caps.activeSoundStrategy = soundDecision.active;
    caps.soundFallbackFromMuteGuard = soundDecision.fallbackFromMuteGuard;
    caps.activeDisplayStrategy = displayDecision.active;
    caps.physicalMonitorsBlanked = in.physicalMonitorsBlanked;
    return caps;
}

HostMediaCapabilities buildHostMediaCapabilities(const CapabilityResolverInputs& in,
                                                 const DisplayStrategyDecision& displayDecision,
                                                 const SoundStrategyDecision& soundDecision) {
    HostMediaCapabilities out;
    out.screen.strategyConfigured = displayDecision.configured;
    out.screen.strategyActive = displayDecision.active;
    out.screen.strategies = displayDecision.strategies;
    out.screen.virtualDisplayDriver = in.virtualDisplayDriver;
    out.screen.hdrMode = in.configuredHdrMode;
    out.screen.hdr10Supported = in.hdr10Supported;
    out.screen.matchClientMode = in.configuredMatchClientMode;
    out.screen.refreshMultiplier = in.configuredRefreshMultiplier;
    out.screen.blankPhysicalSupported = in.blankPhysicalSupported;
    out.screen.blankPhysicalEnabled = in.configuredBlankPhysicalMonitors;
    out.screen.encoderName = in.encoderName;
    out.screen.softwareEncoder = in.softwareEncoder;
    out.screen.displays = in.displays;

    const size_t encCount =
        std::min<size_t>(in.hostScreen.encoderCount, in.hostScreen.encoders.size());
    out.screen.encoders.assign(in.hostScreen.encoders.begin(),
                               in.hostScreen.encoders.begin() +
                                   static_cast<std::ptrdiff_t>(encCount));
    uint32_t encMaxW = 0U;
    uint32_t encMaxH = 0U;
    for (const HostEncoder& enc : out.screen.encoders) {
        encMaxW = std::max(encMaxW, enc.maxWidth);
        encMaxH = std::max(encMaxH, enc.maxHeight);
    }
    if (in.virtualDisplayDriver.installed &&
        in.virtualDisplayDriver.id != VirtualDisplayDriverId::None) {
        out.screen.virtualDisplayMaxWidth =
            encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : uint32_t{7680U};
        out.screen.virtualDisplayMaxHeight =
            encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U) : uint32_t{4320U};
        out.screen.virtualDisplayMaxRefreshHz = in.virtualDisplayDriver.maxRefreshHz;
    }
    uint32_t physMaxHz = in.physicalScreenRefreshHz;
    for (const DisplayDescriptor& disp : in.displays) {
        if (!disp.isVirtual) { physMaxHz = std::max(physMaxHz, disp.refreshHz); }
    }
    out.screen.physicalMaxRefreshHz = physMaxHz;
    out.screen.liveReconfigureSupported = true;

    out.sound.strategyConfigured = soundDecision.configured;
    out.sound.strategyActive = soundDecision.active;
    out.sound.strategies = soundDecision.strategies;
    out.sound.periodMs = soundDecision.periodMs;
    return out;
}

} // namespace satellite::screen
