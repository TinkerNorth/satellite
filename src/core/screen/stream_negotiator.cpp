// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_negotiator.h"

#include <algorithm>

namespace satellite::screen {

bool wantsAudioFromRoute(AudioRouteMode route) noexcept {
    return route != AudioRouteMode::Off && route != AudioRouteMode::PcOnly;
}

uint8_t resolvedAudioChannels(const HostCapabilitiesState& caps, bool soundPlays,
                              const ViewerDescriptor& effective) noexcept {
    if (!soundPlays) { return 0U; }
    const uint8_t picked = pickAudioChannels(effective);
    if (picked == 0U) { return 0U; }
    if (caps.hostSoundMaxChannels > 0U) {
        const uint8_t capped = std::min(picked, caps.hostSoundMaxChannels);
        if (capped >= 8U) { return 8U; }
        if (capped >= 6U) { return 6U; }
        if (capped >= 2U) { return 2U; }
        return capped;
    }
    return picked;
}

std::optional<StreamParams> resolveStreamParams(const HostCapabilitiesState& caps, bool soundPlays,
                                                const HostScreen& env,
                                                const ViewerDescriptor& baseViewer,
                                                const QuickSettings& qs, bool wantsVideo,
                                                bool wantsAudio, bool virtualActive,
                                                ViewerDescriptor* outEffective) noexcept {
    const ViewerDescriptor effective = applyQuickSettings(baseViewer, qs, virtualActive);
    if (outEffective != nullptr) { *outEffective = effective; }
    StreamParams out;
    out.cipher = pickCipher(effective, env);
    out.reportEveryFrames = pickReportEveryFrames(effective.link);
    out.viewerPort = effective.port;
    if (wantsVideo) {
        out.video = pickVideo(effective, env);
        if (!out.video.has_value()) { return std::nullopt; }
    }
    if (wantsAudio && soundPlays) {
        out.audioChannels = resolvedAudioChannels(caps, soundPlays, effective);
    }
    if (!out.video.has_value() && out.audioChannels == 0U) { return std::nullopt; }
    return out;
}

EncodeProfileKey makeEncodeProfileKey(uint32_t displayKey, const VideoParams& video,
                                      const QuickSettings& qs) noexcept {
    EncodeProfileKey k;
    k.displaySourceKey = displayKey;
    k.codec = video.codec;
    k.width = video.width;
    k.height = video.height;
    k.fps = video.fps;
    k.hdr10 = video.hdr10;
    k.chroma = video.chroma;
    const uint64_t bps = qs.maxBitrateKbps && *qs.maxBitrateKbps > 0U
                             ? static_cast<uint64_t>(*qs.maxBitrateKbps) * 1000ULL
                             : pickRates(video).startBps;
    k.bitrateBucketMbps = quantizeBitrateBucketMbps(bps);
    return k;
}

bool shouldMuteHostSpeakers(const std::vector<ManagedStream>& streams) noexcept {
    bool anyAudio = false;
    for (const ManagedStream& ms : streams) {
        const StreamEntry& s = ms.entry;
        if (s.audioRoute == AudioRouteMode::PcOnly || s.audioRoute == AudioRouteMode::Both) {
            return false;
        }
        if (s.hasAudio) { anyAudio = true; }
    }
    return anyAudio;
}

bool hasAnyActiveAudioStream(const std::vector<ManagedStream>& streams) noexcept {
    return std::any_of(streams.begin(), streams.end(),
                       [](const ManagedStream& ms) { return ms.entry.hasAudio; });
}

uint8_t requiredCaptureChannels(const HostCapabilitiesState& caps,
                                const std::vector<ManagedStream>& streams) noexcept {
    uint8_t maxCh = 0U;
    for (const ManagedStream& ms : streams) {
        const StreamEntry& s = ms.entry;
        if (!s.hasAudio) { continue; }
        const uint8_t ch = s.params.audioChannels > 0U ? s.params.audioChannels : s.audioChannels;
        maxCh = std::max(maxCh, ch > 0U ? ch : uint8_t{2U});
    }
    if (maxCh == 0U) { return 0U; }
    if (caps.hostSoundMaxChannels > 0U) { maxCh = std::min(maxCh, caps.hostSoundMaxChannels); }
    if (maxCh >= 8U) { return 8U; }
    if (maxCh >= 6U) { return 6U; }
    return 2U;
}

ValidatedPatchPlan classifyPatch(const StreamEntry& current, const PatchStreamRequest& patch,
                                 const HostCapabilitiesState& caps, bool soundFailed,
                                 const DisplayCatalog& displays) {
    ValidatedPatchPlan plan;
    plan.prevIsVirt = (current.displayKind == DisplaySourceKind::Virtual) ||
                      DisplayCatalog::useVirtualEnvelopeFor(caps,
                                                            current.quickSettings.displayStrategy);

    plan.nextAudioRoute = patch.audioRoute.value_or(current.audioRoute);
    plan.audioRouteChanged = plan.nextAudioRoute != current.audioRoute;
    plan.wantAud = current.transport == StreamTransport::CastWebRtc
                       ? castAudioEnabledForRoute(plan.nextAudioRoute)
                       : wantsAudioFromRoute(plan.nextAudioRoute);
    const bool effectiveSoundPlays =
        caps.hostSoundAvailable && (!soundFailed || (plan.audioRouteChanged && plan.wantAud));
    plan.nextHasAudio = plan.wantAud && effectiveSoundPlays;

    plan.nextAudioSource = patch.audioSource.value_or(current.audioSource);
    plan.nextAudioTargetPid = patch.audioTargetPid.value_or(current.audioTargetPid);
    plan.nextSoundStrategy = patch.soundStrategy.value_or(current.soundStrategy);
    plan.audioConfigChanged = (plan.nextAudioSource != current.audioSource) ||
                              (plan.nextAudioTargetPid != current.audioTargetPid) ||
                              (plan.nextSoundStrategy != current.soundStrategy);

    plan.nextHasVideo = current.hasVideo;
    plan.nextDispId = current.displaySourceId;
    plan.nextDispKey = current.displayKey;
    plan.nextDispKind = current.displayKind;
    if (patch.displayMode.has_value() && *patch.displayMode == DisplayRequestMode::None &&
        current.hasVideo) {
        plan.nextHasVideo = false;
        plan.nextDispId.clear();
        plan.nextDispKey = 0U;
        plan.displayChanged = true;
    } else if (patch.targetDisplayId.has_value() && !patch.targetDisplayId->empty() &&
               *patch.targetDisplayId != current.displaySourceId) {
        const DisplaySourceState* targetDisp = displays.find(*patch.targetDisplayId);
        if (targetDisp == nullptr) {
            plan.error = DomainError::UnknownDisplay;
            return plan;
        }
        plan.nextHasVideo = true;
        plan.nextDispId = targetDisp->sourceId;
        plan.nextDispKey = targetDisp->displayKey;
        plan.nextDispKind = targetDisp->kind;
        plan.displayChanged = true;
    }

    plan.nextQs = patch.quickSettings.has_value()
                      ? mergeQuickSettings(current.quickSettings, *patch.quickSettings)
                      : current.quickSettings;
    plan.rateTuningChanged =
        patch.quickSettings.has_value() && (patch.quickSettings->maxBitrateKbps.has_value() ||
                                            patch.quickSettings->pacingMode.has_value());

    plan.nextIsVirt =
        (plan.nextDispKind == DisplaySourceKind::Virtual) ||
        DisplayCatalog::useVirtualEnvelopeFor(caps, plan.nextQs.displayStrategy);

    if (current.transport == StreamTransport::NativeUdp && current.baseViewer.port != 0U) {
        if (!plan.nextHasVideo && !plan.nextHasAudio) {
            plan.error = DomainError::NothingPlayable;
            return plan;
        }
        const HostScreen env = displays.envelopeForDisplay(caps, plan.nextDispId, plan.nextIsVirt);
        plan.recomputed = resolveStreamParams(caps, effectiveSoundPlays, env, current.baseViewer,
                                              plan.nextQs, plan.nextHasVideo, plan.nextHasAudio,
                                              plan.nextIsVirt, &plan.effViewer);
        if (!plan.recomputed || (plan.nextHasVideo && !plan.recomputed->video) ||
            (!plan.nextHasVideo && plan.nextHasAudio && plan.recomputed->audioChannels == 0U)) {
            plan.error = DomainError::NothingPlayable;
            return plan;
        }
    }
    return plan;
}

AppliedPatchResult applyValidatedPatch(ManagedStream& ms, const ValidatedPatchPlan& plan,
                                       const StreamParams& prevParams, bool prevHasAudio,
                                       AudioRouteMode prevAudioRoute, bool soundPlays,
                                       bool displayChanged, uint32_t freshStreamId,
                                       DomainEffects& effects) {
    AppliedPatchResult res;
    res.structuralChange =
        plan.audioRouteChanged || plan.audioConfigChanged || plan.displayChanged;
    if (plan.audioConfigChanged || plan.displayChanged) { res.fastPath = 2U; }

    StreamEntry& it = ms.entry;
    it.audioRoute = plan.nextAudioRoute;
    it.hasAudio = plan.nextHasAudio;
    it.audioSource = plan.nextAudioSource;
    it.audioTargetPid = plan.nextAudioTargetPid;
    it.soundStrategy = plan.nextSoundStrategy;
    it.hasVideo = plan.nextHasVideo;
    it.displaySourceId = plan.nextDispId;
    it.displayKey = plan.nextDispKey;
    it.displayKind = plan.nextDispKind;
    it.quickSettings = plan.nextQs;
    if (!plan.nextHasVideo) { it.params.video.reset(); }

    if (plan.recomputed.has_value()) {
        const bool codecOrChromaChanged =
            plan.recomputed->video && prevParams.video &&
            (plan.recomputed->video->codec != prevParams.video->codec ||
             plan.recomputed->video->chroma != prevParams.video->chroma);
        const bool audioChChanged = plan.nextHasAudio && prevHasAudio &&
                                    plan.recomputed->audioChannels != prevParams.audioChannels;
        const bool needsReplace = (codecOrChromaChanged && !it.baseViewer.liveCodecSwitch) ||
                                  (audioChChanged && !it.baseViewer.liveAudioSwitch);

        if (needsReplace && freshStreamId != 0U) {
            const uint32_t oldId = it.streamId;
            it.streamId = freshStreamId;
            it.params = *plan.recomputed;
            if (plan.recomputed->audioChannels > 0U) {
                it.audioChannels = plan.recomputed->audioChannels;
            }
            if (plan.recomputed->video) {
                it.encodeKey =
                    makeEncodeProfileKey(it.displayKey, *plan.recomputed->video, it.quickSettings);
            }
            ms.effectiveViewer = plan.effViewer;
            ms.shape = plan.recomputed->video;

            DomainEffect endEff;
            endEff.kind = DomainEffectKind::CloseNativeLane;
            endEff.streamId = oldId;
            endEff.device = it.ownerDevice;
            endEff.reason = EndReason::Restarted;
            effects.push_back(endEff);

            DomainEffect openEff;
            openEff.kind = DomainEffectKind::ReplaceNativeLane;
            openEff.streamId = freshStreamId;
            openEff.replacesStreamId = oldId;
            openEff.device = it.ownerDevice;
            openEff.params = it.params;
            openEff.quickSettings = it.quickSettings;
            openEff.viewerSalt = ms.viewerSalt;
            effects.push_back(openEff);

            res.fastPath = 3U;
            res.replacedStreamId = oldId;
            res.structuralChange = true;
            return res;
        }

        it.params = *plan.recomputed;
        if (plan.recomputed->audioChannels > 0U) {
            it.audioChannels = plan.recomputed->audioChannels;
        }
        if (plan.recomputed->video) {
            it.encodeKey =
                makeEncodeProfileKey(it.displayKey, *plan.recomputed->video, it.quickSettings);
        }
        ms.effectiveViewer = plan.effViewer;
        ms.shape = plan.recomputed->video;

        const bool videoShapeChanged =
            (it.params.video != prevParams.video) || (plan.nextIsVirt != plan.prevIsVirt);
        if (videoShapeChanged || displayChanged) {
            DomainEffect picEff;
            picEff.kind = DomainEffectKind::UpdateNativeLanePicture;
            picEff.streamId = it.streamId;
            picEff.device = it.ownerDevice;
            picEff.params = it.params;
            picEff.quickSettings = it.quickSettings;
            effects.push_back(picEff);
            res.fastPath = std::max<uint8_t>(res.fastPath, 2U);
            res.structuralChange = true;
        }
        if (it.params.audioChannels != prevParams.audioChannels || it.hasAudio != prevHasAudio) {
            DomainEffect sndEff;
            sndEff.kind = DomainEffectKind::UpdateNativeLaneSound;
            sndEff.streamId = it.streamId;
            sndEff.device = it.ownerDevice;
            sndEff.sound = it.hasAudio && it.params.audioChannels > 0U;
            sndEff.params = it.params;
            effects.push_back(sndEff);
            if (audioChChanged) { res.fastPath = std::max<uint8_t>(res.fastPath, 2U); }
            res.structuralChange = true;
        }
        if (plan.rateTuningChanged) {
            DomainEffect tuneEff;
            tuneEff.kind = DomainEffectKind::UpdateNativeLaneRateTuning;
            tuneEff.streamId = it.streamId;
            tuneEff.device = it.ownerDevice;
            tuneEff.quickSettings = it.quickSettings;
            effects.push_back(tuneEff);
        }
    } else if (it.transport == StreamTransport::CastWebRtc) {
        if (plan.audioRouteChanged) {
            const bool wasCastSound = castAudioEnabledForRoute(prevAudioRoute);
            const bool nowCastSound = castAudioEnabledForRoute(it.audioRoute) && soundPlays;
            if (wasCastSound != nowCastSound) {
                DomainEffect castSnd;
                castSnd.kind = DomainEffectKind::SetCastSound;
                castSnd.streamId = it.streamId;
                castSnd.cast = it.castRef;
                castSnd.sound = nowCastSound;
                effects.push_back(castSnd);
            }
        }
        if (plan.rateTuningChanged) {
            DomainEffect castTune;
            castTune.kind = DomainEffectKind::UpdateCastRateTuning;
            castTune.streamId = it.streamId;
            castTune.cast = it.castRef;
            castTune.quickSettings = it.quickSettings;
            effects.push_back(castTune);
        }
    }
    return res;
}

ConvergencePlan buildConvergencePlan(const HostCapabilitiesState& caps,
                                     const DisplayCatalog& displays,
                                     const std::vector<ManagedStream>& streams) {
    ConvergencePlan plan;
    plan.videoStreams.reserve(streams.size());
    plan.audioStreams.reserve(streams.size());

    const std::string primaryId = displays.primaryPhysicalDisplayId(caps);
    for (const ManagedStream& ms : streams) {
        const StreamEntry& s = ms.entry;
        if (s.transport == StreamTransport::CastWebRtc && !plan.activeCastRef.has_value()) {
            plan.activeCastRef = s.castRef;
            plan.activeCastWantsSound = s.hasAudio;
        }
        if (s.hasVideo) {
            ConvergencePlan::WantedVideo v{};
            v.streamId = s.streamId;
            v.transport = s.transport;
            v.displaySourceId = s.displaySourceId;
            v.displayKind = s.displayKind;
            v.nonPrimaryAttach = (s.displayKind == DisplaySourceKind::Physical) &&
                                 !s.displaySourceId.empty() && !primaryId.empty() &&
                                 s.displaySourceId != primaryId;
            v.captureDisplayId =
                s.displayKind == DisplaySourceKind::Virtual
                    ? s.displaySourceId
                    : (!s.displaySourceId.empty() && s.displaySourceId != "primary"
                           ? s.displaySourceId
                           : caps.preferredPhysicalDisplayId);
            if (const DisplaySourceState* disp = displays.find(s.displaySourceId)) {
                v.virtualLeaseId = disp->virtualLeaseId;
            }
            if (s.params.video) {
                v.video = *s.params.video;
                v.initialBitrateBps = pickRates(*s.params.video).startBps;
            }
            v.baseViewer = s.baseViewer;
            v.quickSettings = s.quickSettings;
            v.encodeKey = s.encodeKey;
            v.effectiveHdrMode = s.quickSettings.hdr.value_or(caps.hdrMode);
            v.effectiveDisplayStrategy =
                s.displayKind == DisplaySourceKind::Virtual
                    ? DisplayStrategy::VirtualCapture
                    : (v.nonPrimaryAttach ? DisplayStrategy::PhysicalMirror
                                          : caps.configuredDisplayStrategy);
            v.matchClientMode = caps.matchClientMode;
            v.refreshMultiplier = caps.refreshMultiplier;
            v.isExternal = (s.transport == StreamTransport::GameStream);
            v.allocatingDisplay = (s.state == StreamLifecycleState::AllocatingDisplay);
            plan.videoStreams.push_back(std::move(v));
        }
        if (s.hasAudio) {
            ConvergencePlan::WantedAudio a{};
            a.streamId = s.streamId;
            a.transport = s.transport;
            a.route = s.audioRoute;
            a.source = s.audioSource;
            a.targetPid = s.audioTargetPid;
            a.soundStrategy = s.soundStrategy;
            a.channels = s.params.audioChannels > 0U ? s.params.audioChannels : s.audioChannels;
            plan.audioStreams.push_back(std::move(a));
        }
    }

    plan.requiredCaptureChannels = requiredCaptureChannels(caps, streams);
    plan.muteHostSpeakers = shouldMuteHostSpeakers(streams);
    plan.shouldBlankPhysicalMonitors = displays.shouldBlankPhysicalMonitors(streams);
    plan.blankPhysicalMonitorsEnabled = caps.blankPhysicalMonitors;
    plan.activeVirtualDisplayIds = displays.activeVirtualDisplayIds();
    plan.virtualDisplayAutoFallbackAllowed =
        caps.configuredDisplayStrategy == DisplayStrategy::Auto;
    plan.hasAnyActiveMedia = !streams.empty();
    plan.keepHostAwake = !streams.empty();
    return plan;
}

} // namespace satellite::screen
