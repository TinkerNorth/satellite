// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure stateless stream parameter negotiation, profile-key quantization, audio
// channel/mute-guard aggregation, and atomic PATCH candidate classification.
#pragma once

#include "core/screen/display_catalog.h"
#include "core/screen/screen_domain_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

bool wantsAudioFromRoute(AudioRouteMode route) noexcept;

uint8_t resolvedAudioChannels(const HostCapabilitiesState& caps, bool soundPlays,
                              const ViewerDescriptor& effective) noexcept;

std::optional<StreamParams> resolveStreamParams(const HostCapabilitiesState& caps, bool soundPlays,
                                                const HostScreen& env,
                                                const ViewerDescriptor& baseViewer,
                                                const QuickSettings& qs, bool wantsVideo,
                                                bool wantsAudio, bool virtualActive,
                                                ViewerDescriptor* outEffective = nullptr) noexcept;

EncodeProfileKey makeEncodeProfileKey(uint32_t displayKey, const VideoParams& video,
                                      const QuickSettings& qs) noexcept;

bool shouldMuteHostSpeakers(const std::vector<ManagedStream>& streams) noexcept;
bool hasAnyActiveAudioStream(const std::vector<ManagedStream>& streams) noexcept;
uint8_t requiredCaptureChannels(const HostCapabilitiesState& caps,
                                const std::vector<ManagedStream>& streams) noexcept;

struct ValidatedPatchPlan {
    DomainError error = DomainError::None;
    AudioRouteMode nextAudioRoute = AudioRouteMode::Off;
    bool audioRouteChanged = false;
    bool wantAud = false;
    bool nextHasAudio = false;
    AudioSourceKind nextAudioSource = AudioSourceKind::SystemDefault;
    uint32_t nextAudioTargetPid = 0U;
    SoundStrategy nextSoundStrategy = SoundStrategy::Auto;
    bool audioConfigChanged = false;
    bool nextHasVideo = false;
    std::string nextDispId;
    uint32_t nextDispKey = 0U;
    DisplaySourceKind nextDispKind = DisplaySourceKind::Physical;
    bool displayChanged = false;
    bool prevIsVirt = false;
    bool nextIsVirt = false;
    QuickSettings nextQs{};
    bool rateTuningChanged = false;
    std::optional<StreamParams> recomputed;
    ViewerDescriptor effViewer{};
};

ValidatedPatchPlan classifyPatch(const StreamEntry& current, const PatchStreamRequest& patch,
                                 const HostCapabilitiesState& caps, bool soundFailed,
                                 const DisplayCatalog& displays);

struct AppliedPatchResult {
    uint8_t fastPath = 1U;
    uint32_t replacedStreamId = 0U;
    bool structuralChange = false;
};

AppliedPatchResult applyValidatedPatch(ManagedStream& ms, const ValidatedPatchPlan& plan,
                                       const StreamParams& prevParams, bool prevHasAudio,
                                       AudioRouteMode prevAudioRoute, bool soundPlays,
                                       bool displayChanged, uint32_t freshStreamId,
                                       DomainEffects& effects);

ConvergencePlan buildConvergencePlan(const HostCapabilitiesState& caps,
                                     const DisplayCatalog& displays,
                                     const std::vector<ManagedStream>& streams);

} // namespace satellite::screen
