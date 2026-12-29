// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core synthesis of host display & sound capability probes + user settings
// into DisplayStrategyDecision, SoundStrategyDecision, effective HostScreen
// envelopes, HostCapabilitiesState, and HostMediaCapabilities.
// Zero OS headers, zero locks, zero side effects.
#pragma once

#include "core/platform_info.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_api.h"
#include "core/screen/screen_domain_types.h"
#include "core/screen/sound_port.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

struct CapabilityResolverInputs {
    HostPlatform platform = HostPlatform::Windows;
    uint32_t windowsBuild = 0U;

    // Probed hardware & OS state
    PictureReason pictureReason = PictureReason::NotOnThisSystem;
    SoundReason soundReason = SoundReason::NotOnThisSystem;
    SoundReason soundFailure = SoundReason::None;
    HostScreen rawHostScreen{};
    HostScreen hostScreen{};
    uint32_t physicalScreenWidth = 0U;
    uint32_t physicalScreenHeight = 0U;
    uint32_t physicalScreenRefreshHz = 0U;
    std::string encoderName;
    bool softwareEncoder = false;
    VirtualDisplayDriverInfo virtualDisplayDriver{};
    uint32_t poolMaxVirtualDisplays = 0U;
    bool hasVirtualDisplayPool = false;
    std::vector<DisplayDescriptor> displays;
    bool hdr10Supported = false;
    bool blankPhysicalSupported = false;
    bool physicalMonitorsBlanked = false;
    bool soundVirtualSinkSupported = false;
    bool soundVirtualSinkAvailable = false;
    bool soundMuteBreaksLoopback = false;
    double soundPeriodMs = 5.0;

    // User settings snapshot
    DisplayStrategy configuredDisplayStrategy = DisplayStrategy::Auto;
    bool configuredMatchClientMode = true;
    RefreshMultiplier configuredRefreshMultiplier = RefreshMultiplier::X2;
    bool configuredBlankPhysicalMonitors = false;
    HdrMode configuredHdrMode = HdrMode::Auto;
    SoundStrategy configuredSoundStrategy = SoundStrategy::Auto;
};

void recomputeStrategyDecisions(const CapabilityResolverInputs& in,
                                DisplayStrategyDecision& displayOut,
                                SoundStrategyDecision& soundOut);

DisplayStrategy effectiveDisplayStrategyFor(const CapabilityResolverInputs& in,
                                            std::optional<DisplayStrategyPreference> pref);

SoundStrategy effectiveSoundStrategyFor(const CapabilityResolverInputs& in,
                                        std::optional<SoundStrategy> pref);

HostScreen effectiveHostScreenFor(const CapabilityResolverInputs& in,
                                  DisplayStrategy activeStrategy);

HostCapabilitiesState buildHostCapabilitiesState(const CapabilityResolverInputs& in,
                                                 const DisplayStrategyDecision& displayDecision,
                                                 const SoundStrategyDecision& soundDecision,
                                                 const HostCapabilitiesState& previous);

HostMediaCapabilities buildHostMediaCapabilities(const CapabilityResolverInputs& in,
                                                 const DisplayStrategyDecision& displayDecision,
                                                 const SoundStrategyDecision& soundDecision);

} // namespace satellite::screen
