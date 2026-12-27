// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure macOS CGVirtualDisplay capability/mode selection and CoreAudio Process
// Tap mute-behavior policy (CATapMutedWhenTapped vs CATapUnmuted). Zero Apple
// SDK headers: tested on every CI platform.
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/vdisplay_mode_policy.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace satellite::screen {

struct MacOsVersion {
    uint32_t major = 0U;
    uint32_t minor = 0U;
    uint32_t patch = 0U;

    constexpr bool atLeast(uint32_t reqMajor, uint32_t reqMinor = 0U) const noexcept {
        return major > reqMajor || (major == reqMajor && minor >= reqMinor);
    }
};

struct MacVirtualDisplayProbe {
    MacOsVersion osVersion{};
    bool hasCgVirtualDisplayClass = false;
    bool hasDescriptorClass = false;
    bool hasSettingsClass = false;
    bool hasModeClass = false;
    bool allRequiredSelectorsPresent = false;
    bool screenCapturePermitted = false;
    bool appleSilicon = false;
    bool hevcMain10HardwareAvailable = false;
    uint32_t maxWindowServerRefreshHz = VDISPLAY_MAC_DEFAULT_MAX_HZ;
};

struct MacVirtualDisplayModeSpec {
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t refreshHz = 60U;
    bool operator==(const MacVirtualDisplayModeSpec&) const = default;
};

struct MacVirtualDisplayDecision {
    bool available = false;
    StrategyReason reason = StrategyReason::VDisplayUnsupportedOnOs;
    // Honest macOS invariant: Apple exposes no crash-safe public API to disable
    // built-in panels without risking lockout, so this is always false.
    bool blankPhysicalSupported = false;
    bool hdr10Supported = false;
    bool hiDpi = false;
    uint32_t maxRefreshHz = 60U;
    uint32_t serialNum = 1U;
    uint32_t width = VDISPLAY_FALLBACK_WIDTH;
    uint32_t height = VDISPLAY_FALLBACK_HEIGHT;
    uint32_t selectedRefreshHz = VDISPLAY_FALLBACK_FPS;
    uint32_t sizeWidthMm = 527U;
    uint32_t sizeHeightMm = 296U;
    uint8_t modeCount = 0U;
    std::array<MacVirtualDisplayModeSpec, 4> modes{};
};

enum class MacAudioTapBehavior : uint8_t {
    Unavailable = 0,
    MutedWhenTapped = 1, // CATapMutedWhenTapped (macOS 14.2+)
    Unmuted = 2,         // CATapUnmuted
};

const char* macAudioTapBehaviorName(MacAudioTapBehavior behavior) noexcept;

struct MacAudioStrategyDecision {
    SoundStrategy active = SoundStrategy::LoopbackShared;
    MacAudioTapBehavior tapBehavior = MacAudioTapBehavior::Unavailable;
    bool supported = false;
    bool available = false;
    double periodMs = 5.0;
};

MacVirtualDisplayDecision evaluateMacVirtualDisplay(const MacVirtualDisplayProbe& probe,
                                                    uint32_t clientWidth, uint32_t clientHeight,
                                                    uint32_t clientRefreshHz, double clientScale,
                                                    RefreshMultiplier multiplier,
                                                    std::string_view machineId,
                                                    std::string_view viewerDeviceId) noexcept;

MacAudioStrategyDecision selectMacAudioStrategy(MacOsVersion osVersion, SoundStrategy configured,
                                                bool audioCapturePermitted,
                                                bool hasOutputDevice) noexcept;

} // namespace satellite::screen
