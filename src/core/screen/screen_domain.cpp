// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/screen_domain.h"

#include "core/screen/stream_negotiator.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

ScreenDomain::ScreenDomain(ScreenEpoch& epoch, uint64_t closeWaitUs) noexcept
    : epoch_(epoch), apps_(closeWaitUs) {}

void ScreenDomain::setCapabilities(const HostCapabilitiesState& caps) {
    caps_ = caps;
    caps_.maxVirtualDisplays =
        std::clamp<uint32_t>(caps.maxVirtualDisplays, 0U, HARD_MAX_VIRTUAL_DISPLAYS);
}

void ScreenDomain::updateHostScreenInPlace(const HostScreen& physicalHost,
                                           const HostScreen& virtualHost) noexcept {
    caps_.physicalEnvelope = physicalHost;
    caps_.virtualEnvelope = virtualHost;
    if (caps_.rawHostScreen.encoderCount == 0U) { caps_.rawHostScreen = physicalHost; }
}

DomainEffects ScreenDomain::onHostScreenChanged(const HostScreen& physicalHost,
                                                const HostScreen& virtualHost,
                                                uint32_t freshStreamId) {
    updateHostScreenInPlace(physicalHost, virtualHost);
    LegacyBridgeContext ctx = makeLegacyContext();
    return legacy_.onHostScreenChanged(ctx, freshStreamId);
}

ManagedStream* ScreenDomain::findManagedMut(uint32_t streamId) noexcept {
    for (ManagedStream& ms : streams_) {
        if (ms.entry.streamId == streamId) { return &ms; }
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findStream(uint32_t streamId) const noexcept {
    for (const ManagedStream& ms : streams_) {
        if (ms.entry.streamId == streamId) { return &ms.entry; }
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findDevicePrimaryStream(DeviceRef device) const noexcept {
    for (const ManagedStream& ms : streams_) {
        if (ms.entry.ownerDevice == device && ms.entry.transport == StreamTransport::NativeUdp) {
            return &ms.entry;
        }
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findCastStream(CastRef castRef) const noexcept {
    for (const ManagedStream& ms : streams_) {
        if (ms.entry.transport == StreamTransport::CastWebRtc && ms.entry.castRef == castRef) {
            return &ms.entry;
        }
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findAnyCastStream() const noexcept {
    for (const ManagedStream& ms : streams_) {
        if (ms.entry.transport == StreamTransport::CastWebRtc) { return &ms.entry; }
    }
    return nullptr;
}

void ScreenDomain::emitCastViewerCountNoticeIfNeeded(const std::string& displaySourceId,
                                                     bool joined, DomainEffects& effects) const {
    if (displaySourceId.empty()) { return; }
    const DisplaySourceState* disp = displays_.find(displaySourceId);
    const uint32_t count = disp != nullptr ? std::max<uint32_t>(disp->attachCount, 1U) : 1U;
    for (const ManagedStream& ms : streams_) {
        const StreamEntry& s = ms.entry;
        if (s.transport == StreamTransport::CastWebRtc && s.displaySourceId == displaySourceId &&
            s.castRef != 0U) {
            DomainEffect notice;
            notice.kind = DomainEffectKind::SendCastNotice;
            notice.cast = s.castRef;
            notice.noticeKind = joined ? "viewer-joined" : "viewer-left";
            // D-66 privacy: NEVER include peer device name in TV notice label!
            notice.noticeLabel.clear();
            notice.viewerCount = count;
            effects.push_back(std::move(notice));
        }
    }
}

void ScreenDomain::eraseStreamInternal(size_t idx, EndReason reason, bool recordForOwner,
                                       DomainEffects& effects, bool* releasedVirtual,
                                       uint64_t* releasedLeaseId) {
    if (idx >= streams_.size()) { return; }
    const StreamEntry copy = streams_[idx].entry;
    const uint32_t sid = copy.streamId;

    if (recordForOwner && copy.ownerDevice != 0U) {
        ended_.record(copy.ownerDevice, sid, reason,
                      copy.hasVideo ? EndedWhat::Picture : EndedWhat::Sound, apps_.currentApp(),
                      epoch_.current());
    }

    if (copy.transport == StreamTransport::NativeUdp) {
        DomainEffect eff;
        eff.kind = DomainEffectKind::CloseNativeLane;
        eff.streamId = sid;
        eff.device = copy.ownerDevice;
        eff.reason = reason;
        effects.push_back(eff);
    } else if (copy.transport == StreamTransport::CastWebRtc) {
        DomainEffect eff;
        eff.kind = DomainEffectKind::StopCast;
        eff.streamId = sid;
        eff.cast = copy.castRef;
        eff.device = copy.ownerDevice;
        eff.reason = reason;
        effects.push_back(eff);
    } else if (copy.transport == StreamTransport::GameStream) {
        DomainEffect eff;
        eff.kind = DomainEffectKind::NotifyExternalStop;
        eff.streamId = sid;
        eff.reason = reason;
        effects.push_back(eff);
    }

    streams_.erase(streams_.begin() + static_cast<std::ptrdiff_t>(idx));

    if (copy.hasVideo && !copy.displaySourceId.empty()) {
        displays_.detachDisplayAndMaybeGc(caps_, copy.displaySourceId, effects, releasedVirtual,
                                          releasedLeaseId);
        if (copy.transport != StreamTransport::CastWebRtc) {
            emitCastViewerCountNoticeIfNeeded(copy.displaySourceId, /*joined=*/false, effects);
        }
    }
}

LegacyBridgeContext ScreenDomain::makeLegacyContext() {
    return LegacyBridgeContext{
        caps_,
        soundFailed_,
        displays_,
        apps_,
        governance_,
        ended_,
        streams_,
        [this](size_t idx, EndReason reason, bool recordOwner, DomainEffects& effects) {
            eraseStreamInternal(idx, reason, recordOwner, effects);
        },
        [this]() { bumpEpochAndStampEnded(); },
    };
}

bool ScreenDomain::endAppTiedStreams(std::optional<AppRef> exitedApp, DomainEffects& effects) {
    for (size_t i = streams_.size(); i-- > 0U;) {
        const ManagedStream& ms = streams_[i];
        const bool tiedToApp = ms.legacyManaged || (ms.entry.app == exitedApp);
        if (tiedToApp) {
            eraseStreamInternal(i, EndReason::AppExited, /*recordForOwner=*/true, effects);
        }
    }
    legacy_.syncFromStreams(streams_, apps_);
    return !streams_.empty();
}

void ScreenDomain::bumpEpochAndStampEnded() noexcept { ended_.stampEpoch(epoch_.move()); }

// ---- Commands ----

DomainLegacyPutOutcome ScreenDomain::cmdLegacyPut(DeviceRef caller, std::string_view callerDeviceId,
                                                  std::string_view callerDeviceName,
                                                  DeviceRole callerRole, const ScreenPut& write,
                                                  uint32_t freshStreamId, uint64_t nowUs,
                                                  uint32_t freshCastStreamId) {
    LegacyBridgeContext ctx = makeLegacyContext();
    return legacy_.cmdLegacyPut(ctx, caller, callerDeviceId, callerDeviceName, callerRole, write,
                                freshStreamId, nowUs, freshCastStreamId);
}

DomainCreateStreamOutcome ScreenDomain::cmdCreateStream(
    DeviceRef caller, std::string_view callerDeviceId, std::string_view callerDeviceName,
    DeviceRole callerRole, const CreateStreamRequest& req, uint32_t freshStreamId, uint64_t nowUs) {
    DomainCreateStreamOutcome out;
    if (freshStreamId == 0U) {
        out.error = DomainError::InvalidRequest;
        return out;
    }
    if (req.takeOver && !InputGovernance::canTakeOver(callerRole)) {
        out.error = DomainError::TakeoverRequiresAdmin;
        return out;
    }
    if (streams_.size() >= MAX_ACTIVE_STREAMS && !req.takeOver) {
        out.error = DomainError::StreamLimitReached;
        return out;
    }
    if (req.transport == StreamTransport::CastWebRtc &&
        activeCastStreamCount() >= MAX_CAST_LANES_V8) {
        out.error = DomainError::CastLimitReached;
        return out;
    }
    if (req.app && !apps_.isInstalled(*req.app)) {
        out.error = DomainError::UnknownApp;
        return out;
    }
    if (req.transport == StreamTransport::CastWebRtc && req.castRef == 0U) {
        out.error = DomainError::UnknownTarget;
        return out;
    }

    const bool wantsVideo = req.displayMode != DisplayRequestMode::None;
    const bool wantsAudio = wantsAudioFromRoute(req.audioRoute);
    if (!wantsVideo && !wantsAudio) {
        out.error = DomainError::NothingPlayable;
        return out;
    }
    if (req.transport == StreamTransport::NativeUdp &&
        (!req.viewer.has_value() || req.viewer->port == 0U)) {
        out.error = DomainError::ViewerNeeded;
        return out;
    }

    // 1. Resolve target display source.
    std::string chosenSourceId;
    DisplaySourceKind chosenKind = DisplaySourceKind::Physical;
    bool needsVirtualCreate = false;
    if (wantsVideo) {
        const auto target = displays_.resolveCreateTarget(caps_, req);
        if (target.error != DomainError::None) {
            out.error = target.error;
            out.maxVirtualDisplays = target.maxVirtualDisplays;
            out.fallbackAttachDisplayId = target.fallbackAttachDisplayId;
            out.installedVersion = target.installedVersion;
            out.bundledVersion = target.bundledVersion;
            return out;
        }
        chosenSourceId = target.sourceId;
        chosenKind = target.kind;
        needsVirtualCreate = target.needsVirtualCreate;
    }

    // 2. Resolve StreamParams against the target display's HostScreen envelope (MS-SAT-3C).
    const QuickSettings normalizedQs = mergeQuickSettings(QuickSettings{}, req.quickSettings);
    StreamParams pickedParams{};
    ViewerDescriptor effViewer{};
    if (req.viewer.has_value()) {
        const bool isVirt = chosenKind == DisplaySourceKind::Virtual;
        const HostScreen env = displays_.envelopeForDisplay(caps_, chosenSourceId, isVirt);
        if (wantsAudio && caps_.hostSoundAvailable) { soundFailed_ = false; }
        const std::optional<StreamParams> chosen =
            resolveStreamParams(caps_, soundPlays(), env, *req.viewer, normalizedQs, wantsVideo,
                                wantsAudio, isVirt, &effViewer);
        if (!chosen || (wantsVideo && !chosen->video.has_value()) ||
            (!wantsVideo && wantsAudio && chosen->audioChannels == 0U)) {
            out.error = DomainError::NothingPlayable;
            return out;
        }
        pickedParams = *chosen;
    }

    // 3. Admin takeOver evicts sibling NativeUdp streams cleanly.
    if (req.takeOver) {
        for (size_t i = streams_.size(); i-- > 0U;) {
            if (streams_[i].entry.ownerDevice != caller &&
                streams_[i].entry.transport == StreamTransport::NativeUdp) {
                const uint32_t evictedId = streams_[i].entry.streamId;
                bool relVirt = false;
                uint64_t relLease = 0ULL;
                eraseStreamInternal(i, EndReason::TakenOver, /*recordForOwner=*/true, out.effects,
                                    &relVirt, &relLease);
                out.evictedStreams.push_back(evictedId);
                if (relVirt && relLease != 0ULL) { out.releasedVirtualLeases.push_back(relLease); }
            }
        }
    }

    // 4. Attach display source & emit AcquireVirtualDisplay if needed.
    if (wantsVideo) {
        const uint32_t w =
            chosenKind == DisplaySourceKind::Virtual
                ? req.virtualWidth
                : (caps_.physicalEnvelope.width > 0U ? caps_.physicalEnvelope.width : 1920U);
        const uint32_t h =
            chosenKind == DisplaySourceKind::Virtual
                ? req.virtualHeight
                : (caps_.physicalEnvelope.height > 0U ? caps_.physicalEnvelope.height : 1080U);
        const uint32_t hz =
            chosenKind == DisplaySourceKind::Virtual
                ? req.virtualRefreshHz
                : (caps_.physicalEnvelope.refreshHz > 0U ? caps_.physicalEnvelope.refreshHz : 60U);
        displays_.ensureDisplayAttached(chosenSourceId, chosenKind, w, h, hz,
                                        chosenKind == DisplaySourceKind::Virtual ? req.virtualHdr10
                                                                                 : false);
        if (needsVirtualCreate) {
            DomainEffect acq;
            acq.kind = DomainEffectKind::AcquireVirtualDisplay;
            acq.streamId = freshStreamId;
            acq.displaySourceId = chosenSourceId;
            acq.virtualWidth = w;
            acq.virtualHeight = h;
            acq.virtualRefreshHz = hz;
            acq.virtualHdr10 = req.virtualHdr10;
            out.effects.push_back(std::move(acq));
        }
    }

    // 5. Insert unified ManagedStream.
    const StreamInputPolicy policy =
        governance_.resolveCreatePolicy(caps_, callerRole, req.transport, req.requestedInputMode);
    ManagedStream ms;
    StreamEntry& entry = ms.entry;
    entry.streamId = freshStreamId;
    entry.ownerDevice = caller;
    entry.ownerDeviceId = std::string(callerDeviceId);
    entry.ownerDeviceName = std::string(callerDeviceName);
    entry.ownerRole = callerRole;
    entry.transport = req.transport;
    entry.state =
        needsVirtualCreate ? StreamLifecycleState::AllocatingDisplay : StreamLifecycleState::Live;
    entry.displaySourceId = chosenSourceId;
    entry.displayKey = chosenSourceId.empty() ? 0U : displayKeyFromId(chosenSourceId);
    entry.displayKind = chosenKind;
    entry.hasVideo = wantsVideo;
    entry.hasAudio =
        req.transport == StreamTransport::CastWebRtc
            ? (castAudioEnabledForRoute(req.audioRoute) && soundPlays())
            : (wantsAudio && (req.viewer ? pickedParams.audioChannels > 0U : soundPlays()));
    entry.castRef = req.castRef;
    entry.inputPolicy = policy;
    entry.prePanicMode = policy.mode;
    entry.audioRoute = req.audioRoute;
    entry.audioSource = req.audioSource;
    entry.audioTargetPid = req.audioTargetPid;
    entry.soundStrategy = req.soundStrategy;
    entry.audioChannels = pickedParams.audioChannels > 0U ? pickedParams.audioChannels : 2U;
    entry.app =
        req.app ? req.app
                : (apps_.currentApp() ? apps_.currentApp() : std::optional<AppRef>(DESKTOP_APP));
    entry.params = pickedParams;
    if (req.viewer) { entry.baseViewer = *req.viewer; }
    entry.quickSettings = normalizedQs;
    if (pickedParams.video) {
        entry.encodeKey = makeEncodeProfileKey(entry.displayKey, *pickedParams.video, normalizedQs);
    }
    entry.createdAtUs = nowUs;

    ms.effectiveViewer = effViewer;
    ms.shape = pickedParams.video;
    if (req.viewer) { ms.viewerSalt = req.viewer->salt; }
    ms.legacyManaged = false;

    streams_.push_back(std::move(ms));
    ended_.clearForDevice(caller);

    if (req.transport == StreamTransport::NativeUdp) {
        DomainEffect openEff;
        openEff.kind = DomainEffectKind::OpenNativeLane;
        openEff.streamId = freshStreamId;
        openEff.device = caller;
        openEff.params = streams_.back().entry.params;
        openEff.quickSettings = streams_.back().entry.quickSettings;
        openEff.viewerSalt = req.viewer ? req.viewer->salt : ViewerSalt{};
        out.effects.push_back(std::move(openEff));
        if (wantsVideo) {
            emitCastViewerCountNoticeIfNeeded(chosenSourceId, /*joined=*/true, out.effects);
        }
    } else if (req.transport == StreamTransport::CastWebRtc) {
        DomainEffect castEff;
        castEff.kind = DomainEffectKind::StartCast;
        castEff.streamId = freshStreamId;
        castEff.cast = req.castRef;
        castEff.device = caller;
        castEff.sound = castAudioEnabledForRoute(req.audioRoute) && soundPlays();
        if (const DisplaySourceState* d = displays_.find(chosenSourceId)) {
            castEff.viewerCount = std::max<uint32_t>(d->attachCount, 1U);
        }
        out.effects.push_back(std::move(castEff));
    }

    if (req.app) {
        apps_.makeCurrentApp(*req.app, nowUs, out.effects);
    } else {
        apps_.setCurrentAppIfEmpty(DESKTOP_APP);
    }

    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    out.effects.push_back(syncPol);

    legacy_.syncFromStreams(streams_, apps_);
    bumpEpochAndStampEnded();

    out.error = DomainError::None;
    out.streamId = freshStreamId;
    out.displaySourceId = chosenSourceId;
    out.needsVirtualDisplayCreate = needsVirtualCreate;
    return out;
}

DomainPatchStreamOutcome ScreenDomain::cmdPatchStream(DeviceRef caller, DeviceRole callerRole,
                                                      uint32_t streamId,
                                                      const PatchStreamRequest& patch,
                                                      uint32_t freshStreamId, uint64_t /*nowUs*/) {
    DomainPatchStreamOutcome out;
    ManagedStream* const ms = findManagedMut(streamId);
    if (ms == nullptr) {
        out.error = DomainError::UnknownStream;
        return out;
    }
    StreamEntry& it = ms->entry;
    if (!InputGovernance::canModifyStream(caller, callerRole, it)) {
        out.error = DomainError::Forbidden;
        return out;
    }

    const StreamParams prevParams = it.params;
    const bool prevHasAudio = it.hasAudio;
    const AudioRouteMode prevAudioRoute = it.audioRoute;
    const std::string prevDispId = it.displaySourceId;

    const ValidatedPatchPlan plan = classifyPatch(it, patch, caps_, soundFailed_, displays_);
    if (plan.error != DomainError::None) {
        out.error = plan.error;
        return out;
    }

    // Validation succeeded — commit mutations atomically.
    if (plan.audioRouteChanged && plan.wantAud && caps_.hostSoundAvailable) {
        soundFailed_ = false;
    }

    if (plan.displayChanged) {
        if (plan.nextHasVideo && !plan.nextDispId.empty()) {
            if (DisplaySourceState* nd = displays_.findMut(plan.nextDispId)) { ++nd->attachCount; }
        }
        if (!prevDispId.empty()) {
            displays_.detachDisplayAndMaybeGc(caps_, prevDispId, out.effects,
                                              &out.releaseDetachedVirtualDisplay,
                                              &out.releasedVirtualLeaseId);
            if (it.transport != StreamTransport::CastWebRtc) {
                emitCastViewerCountNoticeIfNeeded(prevDispId, /*joined=*/false, out.effects);
            }
        }
        if (plan.nextHasVideo && !plan.nextDispId.empty() &&
            it.transport != StreamTransport::CastWebRtc) {
            emitCastViewerCountNoticeIfNeeded(plan.nextDispId, /*joined=*/true, out.effects);
        }
        out.displayChanged = true;
        out.detachedDisplayId = prevDispId;
    }

    const AppliedPatchResult applied =
        applyValidatedPatch(*ms, plan, prevParams, prevHasAudio, prevAudioRoute, soundPlays(),
                            out.displayChanged, freshStreamId, out.effects);

    if (applied.structuralChange) {
        legacy_.syncFromStreams(streams_, apps_);
        bumpEpochAndStampEnded();
    }
    out.error = DomainError::None;
    out.fastPath = applied.fastPath;
    out.replacedStreamId = applied.replacedStreamId;
    out.streamId = it.streamId;
    return out;
}

DomainDeleteStreamOutcome ScreenDomain::cmdDeleteStream(DeviceRef caller, DeviceRole callerRole,
                                                        uint32_t streamId, bool stopApp,
                                                        uint64_t nowUs) {
    DomainDeleteStreamOutcome out;
    size_t foundIdx = streams_.size();
    for (size_t i = 0U; i < streams_.size(); ++i) {
        if (streams_[i].entry.streamId == streamId) {
            foundIdx = i;
            break;
        }
    }
    if (foundIdx == streams_.size()) {
        out.error = DomainError::UnknownStream;
        return out;
    }
    const StreamEntry& target = streams_[foundIdx].entry;
    if (!InputGovernance::canModifyStream(caller, callerRole, target)) {
        out.error = DomainError::Forbidden;
        return out;
    }

    out.existed = true;
    out.transport = target.transport;
    out.detachedDisplayId = target.displaySourceId;

    const bool adminStoppingPeer =
        (callerRole == DeviceRole::Admin && target.ownerDevice != caller);
    const EndReason reason = adminStoppingPeer ? EndReason::AdminStopped : EndReason::Stopped;
    const bool recordForOwner = (caller != target.ownerDevice);

    eraseStreamInternal(foundIdx, reason, recordForOwner, out.effects, &out.releaseVirtualDisplay,
                        &out.releasedVirtualLeaseId);

    if (stopApp && apps_.currentApp() && *apps_.currentApp() != DESKTOP_APP) {
        const DomainCloseAppOutcome closed =
            cmdCloseApp(caller, callerRole, apps_.currentApp(), nowUs, /*force=*/false);
        for (const DomainEffect& eff : closed.effects) { out.effects.push_back(eff); }
    }

    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    out.effects.push_back(syncPol);

    legacy_.syncFromStreams(streams_, apps_);
    bumpEpochAndStampEnded();
    out.error = DomainError::None;
    return out;
}

DomainCloseAppOutcome ScreenDomain::cmdCloseApp(DeviceRef caller, DeviceRole callerRole,
                                                std::optional<AppRef> app, uint64_t nowUs,
                                                bool force) {
    DomainCloseAppOutcome out;
    if (!app || !apps_.isInstalled(*app)) {
        out.result = DomainCloseResult::UnknownApp;
        return out;
    }
    if (*app == DESKTOP_APP) {
        out.result = DomainCloseResult::NotClosable;
        return out;
    }
    if (!InputGovernance::canCloseApp(caller, callerRole, streams_)) {
        out.result = DomainCloseResult::Forbidden;
        return out;
    }

    const bool wasStartingCurrent = !apps_.isRunning(*app) && apps_.currentApp() == *app;
    if (wasStartingCurrent) {
        for (size_t i = streams_.size(); i-- > 0U;) {
            const bool recordOwner = streams_[i].entry.ownerDevice != caller;
            eraseStreamInternal(i, EndReason::Closed, recordOwner, out.effects);
        }
    }
    const auto flags = apps_.beginClose(*app, nowUs, force, out.effects);
    if (flags.cancelledStartingApp) { legacy_.syncFromStreams(streams_, apps_); }
    if (flags.changed) { bumpEpochAndStampEnded(); }
    return out;
}

DomainError ScreenDomain::cmdSetInputPolicy(DeviceRef caller, DeviceRole callerRole,
                                            uint32_t streamId, InputControlMode requestedMode,
                                            DomainEffects& effects) {
    ManagedStream* const ms = findManagedMut(streamId);
    if (ms == nullptr) { return DomainError::UnknownStream; }
    const DomainError err =
        governance_.applyInputPolicy(caller, callerRole, ms->entry, requestedMode, effects);
    if (err == DomainError::None) { bumpEpochAndStampEnded(); }
    return err;
}

DomainError ScreenDomain::cmdSetPanicMute(DeviceRole callerRole, bool muted,
                                          DomainEffects& effects) {
    bool changed = false;
    const DomainError err =
        governance_.applyPanicMute(callerRole, muted, streams_, effects, changed);
    if (err == DomainError::None && changed) { bumpEpochAndStampEnded(); }
    return err;
}

DomainCreateStreamOutcome ScreenDomain::cmdStartCastAdmin(CastRef castRef, bool sound,
                                                          uint32_t freshStreamId, uint64_t nowUs) {
    if (const StreamEntry* existing = findCastStream(castRef)) {
        DomainCreateStreamOutcome out;
        out.streamId = existing->streamId;
        out.displaySourceId = existing->displaySourceId;
        const AudioRouteMode targetRoute = sound ? AudioRouteMode::WithStream : AudioRouteMode::Off;
        if (existing->audioRoute != targetRoute) {
            PatchStreamRequest patch;
            patch.audioRoute = targetRoute;
            const auto patched =
                cmdPatchStream(0U, DeviceRole::Admin, existing->streamId, patch, 0U, nowUs);
            out.effects = patched.effects;
        }
        return out;
    }

    DomainEffects priorStopEffects;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].entry.transport == StreamTransport::CastWebRtc &&
            streams_[i].entry.castRef != castRef) {
            eraseStreamInternal(i, EndReason::TakenOver, /*recordForOwner=*/true, priorStopEffects);
        }
    }

    CreateStreamRequest req;
    req.transport = StreamTransport::CastWebRtc;
    req.castRef = castRef;
    req.displayMode = DisplayRequestMode::Auto;
    req.audioRoute = sound ? AudioRouteMode::WithStream : AudioRouteMode::Off;
    DomainCreateStreamOutcome created =
        cmdCreateStream(0U, "host-admin", "Host", DeviceRole::Admin, req, freshStreamId, nowUs);
    if (!priorStopEffects.empty()) {
        priorStopEffects.insert(priorStopEffects.end(), created.effects.begin(),
                                created.effects.end());
        created.effects = std::move(priorStopEffects);
    }
    return created;
}

DomainEffects ScreenDomain::cmdStopEverywhere(EndReason reason) {
    DomainEffects effects;
    if (streams_.empty() && !legacy_.hasLegacyPlace()) { return effects; }
    for (size_t i = streams_.size(); i-- > 0U;) {
        eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
    }
    legacy_.clearAll();
    apps_.clearDesktopIfIdle();
    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    effects.push_back(syncPol);
    bumpEpochAndStampEnded();
    return effects;
}

DomainCreateStreamOutcome
ScreenDomain::cmdRegisterExternalPeer(uint32_t streamId, std::string_view clientId,
                                      std::string_view clientName,
                                      const std::string& targetDisplayId, const VideoParams& video,
                                      bool withAudio, uint8_t audioChannels, uint64_t nowUs) {
    DomainCreateStreamOutcome out;
    if (streamId == 0U || streams_.size() >= MAX_ACTIVE_STREAMS) {
        out.error = streams_.size() >= MAX_ACTIVE_STREAMS ? DomainError::StreamLimitReached
                                                          : DomainError::InvalidRequest;
        return out;
    }
    std::string chosenSourceId = targetDisplayId;
    if (chosenSourceId.empty() || displays_.find(chosenSourceId) == nullptr) {
        chosenSourceId = primaryPhysicalDisplayId();
        if (chosenSourceId.empty()) { chosenSourceId = "primary"; }
    }
    const DisplaySourceKind kind = displays_.find(chosenSourceId) != nullptr
                                       ? displays_.find(chosenSourceId)->kind
                                       : DisplaySourceKind::Physical;
    displays_.ensureDisplayAttached(chosenSourceId, kind, video.width, video.height, video.fps,
                                    video.hdr10);

    ManagedStream ms;
    StreamEntry& entry = ms.entry;
    entry.streamId = streamId;
    entry.ownerDevice = 0U;
    entry.ownerDeviceId = std::string(clientId);
    entry.ownerDeviceName = std::string(clientName);
    entry.ownerRole = DeviceRole::Admin;
    entry.transport = StreamTransport::GameStream;
    entry.state = StreamLifecycleState::Live;
    entry.displaySourceId = chosenSourceId;
    entry.displayKey = displayKeyFromId(chosenSourceId);
    entry.displayKind = kind;
    entry.hasVideo = true;
    entry.hasAudio = withAudio && audioChannels > 0U;
    entry.inputPolicy = StreamInputPolicy::fromMode(InputControlMode::Interactive);
    entry.prePanicMode = InputControlMode::Interactive;
    entry.audioRoute = withAudio ? AudioRouteMode::WithStream : AudioRouteMode::Off;
    entry.audioChannels = audioChannels > 0U ? audioChannels : 2U;
    entry.params.video = video;
    entry.params.audioChannels = entry.hasAudio ? entry.audioChannels : 0U;
    entry.encodeKey = makeEncodeProfileKey(entry.displayKey, video, {});
    entry.createdAtUs = nowUs;
    ms.legacyManaged = false;
    streams_.push_back(std::move(ms));

    emitCastViewerCountNoticeIfNeeded(chosenSourceId, /*joined=*/true, out.effects);
    bumpEpochAndStampEnded();
    out.error = DomainError::None;
    out.streamId = streamId;
    out.displaySourceId = chosenSourceId;
    return out;
}

DomainDeleteStreamOutcome ScreenDomain::cmdUnregisterExternalPeer(uint32_t streamId,
                                                                  EndReason reason) {
    DomainDeleteStreamOutcome out;
    for (size_t i = 0U; i < streams_.size(); ++i) {
        if (streams_[i].entry.streamId == streamId) {
            out.existed = true;
            out.transport = streams_[i].entry.transport;
            out.detachedDisplayId = streams_[i].entry.displaySourceId;
            eraseStreamInternal(i, reason, /*recordForOwner=*/false, out.effects,
                                &out.releaseVirtualDisplay, &out.releasedVirtualLeaseId);
            legacy_.syncFromStreams(streams_, apps_);
            bumpEpochAndStampEnded();
            return out;
        }
    }
    out.error = DomainError::UnknownStream;
    return out;
}

// ---- Asynchronous / Platform Events ----

DomainEffects ScreenDomain::onAppsUpdated(const AppPresences& apps, uint32_t revision) {
    DomainEffects effects;
    if (apps_.onAppsUpdated(apps, revision, effects, [this, &effects](std::optional<AppRef> app) {
            return endAppTiedStreams(app, effects);
        })) {
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onAppStartFailed(AppRef app) {
    DomainEffects effects;
    if (!apps_.onAppStartFailed(app)) { return effects; }
    for (size_t i = streams_.size(); i-- > 0U;) {
        eraseStreamInternal(i, EndReason::LaunchFailed, /*recordForOwner=*/true, effects);
    }
    legacy_.syncFromStreams(streams_, apps_);
    bumpEpochAndStampEnded();
    return effects;
}

DomainEffects ScreenDomain::onAppCloseRefused(AppRef app) {
    if (apps_.onAppCloseRefused(app)) { bumpEpochAndStampEnded(); }
    return {};
}

void ScreenDomain::onVirtualDisplayAcquired(const std::string& sourceId, uint64_t leaseId,
                                            uint32_t width, uint32_t height, uint32_t refreshHz,
                                            bool hdr10) {
    displays_.onVirtualDisplayAcquired(sourceId, leaseId, width, height, refreshHz, hdr10);
    bool transitioned = false;
    for (ManagedStream& ms : streams_) {
        if (ms.entry.displaySourceId == sourceId &&
            ms.entry.state == StreamLifecycleState::AllocatingDisplay) {
            ms.entry.state = StreamLifecycleState::Live;
            transitioned = true;
        }
    }
    if (transitioned) { bumpEpochAndStampEnded(); }
}

DomainEffects ScreenDomain::onVirtualDisplayAcquireFailed(const std::string& sourceId,
                                                          EndReason reason) {
    DomainEffects effects;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].entry.displaySourceId == sourceId) {
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
        }
    }
    legacy_.syncFromStreams(streams_, apps_);
    if (!effects.empty()) { bumpEpochAndStampEnded(); }
    return effects;
}

DomainEffects ScreenDomain::onStreamFailed(uint32_t streamId, EndReason reason) {
    DomainEffects effects;
    for (size_t i = 0U; i < streams_.size(); ++i) {
        if (streams_[i].entry.streamId == streamId) {
            const DeviceRef owner = streams_[i].entry.ownerDevice;
            const bool hadAudio = streams_[i].entry.hasAudio;
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
            if (hadAudio) { legacy_.clearDedicatedSoundFor(owner); }
            legacy_.syncFromStreams(streams_, apps_);
            bumpEpochAndStampEnded();
            return effects;
        }
    }
    return effects;
}

DomainEffects ScreenDomain::onCastFailed(CastRef castRef, EndReason reason) {
    DomainEffects effects;
    bool removed = false;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].entry.transport == StreamTransport::CastWebRtc &&
            streams_[i].entry.castRef == castRef) {
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
            removed = true;
        }
    }
    const bool clearedPlace = legacy_.clearCastPlaceIf(castRef);
    if (!removed && !clearedPlace) { return effects; }
    legacy_.syncFromStreams(streams_, apps_);
    bumpEpochAndStampEnded();
    return effects;
}

DomainEffects ScreenDomain::onHostSoundAvailabilityChanged(bool available, uint8_t maxChannels,
                                                           uint8_t capturedChannels) {
    caps_.hostSoundAvailable = available;
    if (maxChannels > 0U) { caps_.hostSoundMaxChannels = maxChannels; }
    if (capturedChannels > 0U) { caps_.capturedAudioChannels = capturedChannels; }
    return available ? DomainEffects{} : onSoundFailed();
}

DomainEffects ScreenDomain::onSoundFailed() {
    DomainEffects effects;
    soundFailed_ = true;
    bool changed = false;
    for (size_t i = streams_.size(); i-- > 0U;) {
        StreamEntry& s = streams_[i].entry;
        if (!s.hasAudio) { continue; }
        if (!s.hasVideo) {
            eraseStreamInternal(i, EndReason::CaptureFailed, /*recordForOwner=*/true, effects);
            changed = true;
        } else {
            s.hasAudio = false;
            s.params.audioChannels = 0U;
            if (s.transport == StreamTransport::NativeUdp) {
                DomainEffect eff;
                eff.kind = DomainEffectKind::UpdateNativeLaneSound;
                eff.streamId = s.streamId;
                eff.device = s.ownerDevice;
                eff.sound = false;
                eff.params = s.params;
                effects.push_back(eff);
            } else if (s.transport == StreamTransport::CastWebRtc) {
                DomainEffect eff;
                eff.kind = DomainEffectKind::SetCastSound;
                eff.cast = s.castRef;
                eff.sound = false;
                effects.push_back(eff);
            }
            changed = true;
        }
    }
    if (legacy_.clearSoundPlace()) { changed = true; }
    if (changed) {
        legacy_.syncFromStreams(streams_, apps_);
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onSessionEnded(DeviceRef device, EndReason reason) {
    DomainEffects effects;
    bool changed = false;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].entry.ownerDevice == device &&
            streams_[i].entry.transport != StreamTransport::CastWebRtc) {
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
            changed = true;
        }
    }
    if (legacy_.soundRoute().kind == SoundRouteKind::Device &&
        legacy_.soundRoute().holder == device) {
        legacy_.clearDedicatedSoundFor(device);
        changed = true;
    }
    if (changed) {
        DomainEffect syncPol;
        syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
        effects.push_back(syncPol);
        legacy_.syncFromStreams(streams_, apps_);
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onDeviceRemoved(DeviceRef device) {
    DomainEffects effects;
    bool changed = false;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].entry.ownerDevice != device) { continue; }
        const EndReason r = streams_[i].entry.transport == StreamTransport::CastWebRtc
                                ? EndReason::Stopped
                                : EndReason::SessionClosed;
        eraseStreamInternal(i, r, /*recordForOwner=*/true, effects);
        changed = true;
    }
    if (legacy_.soundRoute().kind == SoundRouteKind::Device &&
        legacy_.soundRoute().holder == device) {
        legacy_.clearDedicatedSoundFor(device);
        changed = true;
    }
    if (changed) {
        DomainEffect syncPol;
        syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
        effects.push_back(syncPol);
        legacy_.syncFromStreams(streams_, apps_);
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onTick(uint64_t nowUs) {
    DomainEffects effects;
    bool changed = apps_.onTick(nowUs, effects, [this, &effects](std::optional<AppRef> app) {
        return endAppTiedStreams(app, effects);
    });
    if (ended_.expire(nowUs)) { changed = true; }
    if (changed || !effects.empty()) { bumpEpochAndStampEnded(); }
    return effects;
}

std::optional<uint64_t> ScreenDomain::nextDueUs() const noexcept {
    const auto a = apps_.nextDueUs();
    const auto b = ended_.nextDueUs();
    if (a && b) { return std::min(*a, *b); }
    return a ? a : b;
}

void ScreenDomain::forgetDevice(DeviceRef device) {
    if (ended_.clearForDevice(device)) { bumpEpochAndStampEnded(); }
}

// ---- Queries & Enriched Declarative ConvergencePlan ----

uint32_t ScreenDomain::activeCastStreamCount() const noexcept {
    uint32_t count = 0U;
    for (const ManagedStream& ms : streams_) {
        if (ms.entry.transport == StreamTransport::CastWebRtc) { ++count; }
    }
    return count;
}

bool ScreenDomain::shouldMuteHostSpeakers() const noexcept {
    return satellite::screen::shouldMuteHostSpeakers(streams_);
}

bool ScreenDomain::hasAnyActiveAudioStream() const noexcept {
    return satellite::screen::hasAnyActiveAudioStream(streams_);
}

uint8_t ScreenDomain::requiredCaptureChannels() const noexcept {
    return satellite::screen::requiredCaptureChannels(caps_, streams_);
}

std::optional<QuickSettings> ScreenDomain::streamQuickSettings(uint32_t streamId) const noexcept {
    if (const StreamEntry* s = findStream(streamId)) { return s->quickSettings; }
    return std::nullopt;
}

uint32_t ScreenDomain::activeStreamOf(DeviceRef device) const noexcept {
    if (const StreamEntry* s = findDevicePrimaryStream(device)) { return s->streamId; }
    return 0U;
}

ConvergencePlan ScreenDomain::convergencePlan() const {
    return buildConvergencePlan(caps_, displays_, streams_);
}

} // namespace satellite::screen
