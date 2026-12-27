// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/mac_vdisplay_policy.h"

#include <algorithm>
#include <cmath>

namespace satellite::screen {

namespace {

constexpr uint32_t MAC_VDISPLAY_MIN_OS_MAJOR = 15U;
constexpr uint32_t MAC_AUDIO_TAP_MIN_OS_MAJOR = 14U;
constexpr uint32_t MAC_AUDIO_TAP_MIN_OS_MINOR = 2U;
// Standard 24" class reference diagonal width (mm) scaled to client aspect ratio.
constexpr double REFERENCE_DISPLAY_WIDTH_MM = 527.0;

} // namespace

const char* macAudioTapBehaviorName(MacAudioTapBehavior behavior) noexcept {
    switch (behavior) {
    case MacAudioTapBehavior::Unavailable:
        return "unavailable";
    case MacAudioTapBehavior::MutedWhenTapped:
        return "CATapMutedWhenTapped";
    case MacAudioTapBehavior::Unmuted:
        return "CATapUnmuted";
    }
    return "unavailable";
}

MacVirtualDisplayDecision evaluateMacVirtualDisplay(const MacVirtualDisplayProbe& probe,
                                                    uint32_t clientWidth, uint32_t clientHeight,
                                                    uint32_t clientRefreshHz, double clientScale,
                                                    RefreshMultiplier multiplier,
                                                    std::string_view machineId,
                                                    std::string_view viewerDeviceId) noexcept {
    MacVirtualDisplayDecision out;
    out.blankPhysicalSupported = false;
    out.serialNum = deriveClientDisplaySerial(machineId, viewerDeviceId);

    if (!probe.osVersion.atLeast(MAC_VDISPLAY_MIN_OS_MAJOR, 0U)) {
        out.available = false;
        out.reason = StrategyReason::VDisplayOsTooOld;
        return out;
    }
    const bool classesReady = probe.hasCgVirtualDisplayClass && probe.hasDescriptorClass &&
                              probe.hasSettingsClass && probe.hasModeClass &&
                              probe.allRequiredSelectorsPresent;
    if (!classesReady) {
        out.available = false;
        out.reason = StrategyReason::VDisplayUnsupportedOnOs;
        return out;
    }

    const uint32_t ceilingHz =
        snapMacRefreshHz(probe.maxWindowServerRefreshHz > 0U ? probe.maxWindowServerRefreshHz
                                                             : VDISPLAY_MAC_DEFAULT_MAX_HZ,
                         probe.maxWindowServerRefreshHz > 0U ? probe.maxWindowServerRefreshHz
                                                             : VDISPLAY_MAC_DEFAULT_MAX_HZ);

    VirtualDisplayModeRequest modeReq;
    modeReq.platform = HostPlatform::MacOS;
    modeReq.driverId = VirtualDisplayDriverId::CgVirtualDisplay;
    modeReq.macMaxRefreshHz = ceilingHz;
    modeReq.viewerDisplayWidth = clientWidth;
    modeReq.viewerDisplayHeight = clientHeight;
    modeReq.viewerDisplayRefreshHz = clientRefreshHz;
    modeReq.viewerCodecMaxWidth = 3840U;
    modeReq.viewerCodecMaxHeight = 2160U;
    modeReq.viewerCodecMaxFps = ceilingHz;
    modeReq.hostEncoderMaxWidth = 8192U;
    modeReq.hostEncoderMaxHeight = 4320U;
    modeReq.hostEncoderMaxFps = ceilingHz;
    modeReq.refreshMultiplier = multiplier;
    modeReq.hdr10Requested = true;
    modeReq.hdr10Supported = probe.appleSilicon && probe.hevcMain10HardwareAvailable;

    const VirtualDisplayMode negotiated = computeVirtualDisplayMode(modeReq);

    out.available = true;
    out.reason = StrategyReason::None;
    out.hdr10Supported = probe.appleSilicon && probe.hevcMain10HardwareAvailable;
    out.hiDpi = clientScale > 1.01;
    out.maxRefreshHz = ceilingHz;
    out.width = negotiated.width;
    out.height = negotiated.height;
    out.selectedRefreshHz = negotiated.virtualRefreshHz;

    out.sizeWidthMm = static_cast<uint32_t>(std::lround(REFERENCE_DISPLAY_WIDTH_MM));
    const double aspectHeight = REFERENCE_DISPLAY_WIDTH_MM * static_cast<double>(out.height) /
                                static_cast<double>(out.width);
    out.sizeHeightMm = static_cast<uint32_t>(std::max<long>(100L, std::lround(aspectHeight)));

    // Populate discrete supported modes (primary selected rate first, then 60 Hz fallback).
    out.modes[out.modeCount++] = {out.width, out.height, out.selectedRefreshHz};
    if (out.selectedRefreshHz != 60U) { out.modes[out.modeCount++] = {out.width, out.height, 60U}; }
    if (ceilingHz >= 120U && out.selectedRefreshHz != 120U) {
        out.modes[out.modeCount++] = {out.width, out.height, 120U};
    }
    return out;
}

MacAudioStrategyDecision selectMacAudioStrategy(MacOsVersion osVersion, SoundStrategy configured,
                                                bool audioCapturePermitted,
                                                bool hasOutputDevice) noexcept {
    MacAudioStrategyDecision out;
    out.periodMs = 5.0;
    out.supported = osVersion.atLeast(MAC_AUDIO_TAP_MIN_OS_MAJOR, MAC_AUDIO_TAP_MIN_OS_MINOR);
    if (!out.supported) {
        out.available = false;
        out.active = SoundStrategy::LoopbackShared;
        out.tapBehavior = MacAudioTapBehavior::Unavailable;
        return out;
    }

    out.available = audioCapturePermitted && hasOutputDevice;
    switch (configured) {
    case SoundStrategy::Auto:
    case SoundStrategy::VirtualSink:
        out.active = SoundStrategy::VirtualSink;
        out.tapBehavior = MacAudioTapBehavior::MutedWhenTapped;
        break;
    case SoundStrategy::LoopbackShared:
        out.active = SoundStrategy::LoopbackShared;
        out.tapBehavior = MacAudioTapBehavior::Unmuted;
        break;
    }
    return out;
}

} // namespace satellite::screen
