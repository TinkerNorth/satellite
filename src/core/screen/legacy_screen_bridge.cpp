// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/legacy_screen_bridge.h"

#include "core/screen/stream_negotiator.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

namespace {

const ManagedStream* findCastManaged(const std::vector<ManagedStream>& streams,
                                     CastRef castRef) noexcept {
    for (const ManagedStream& ms : streams) {
        if (ms.entry.transport == StreamTransport::CastWebRtc && ms.entry.castRef == castRef) {
            return &ms;
        }
    }
    return nullptr;
}

const ManagedStream* findAnyCastManaged(const std::vector<ManagedStream>& streams) noexcept {
    for (const ManagedStream& ms : streams) {
        if (ms.entry.transport == StreamTransport::CastWebRtc) { return &ms; }
    }
    return nullptr;
}

bool hasStreamId(const std::vector<ManagedStream>& streams, uint32_t streamId) noexcept {
    for (const ManagedStream& ms : streams) {
        if (ms.entry.streamId == streamId) { return true; }
    }
    return false;
}

bool hasNativeStreamFor(const std::vector<ManagedStream>& streams, DeviceRef caller) noexcept {
    for (const ManagedStream& ms : streams) {
        if (ms.entry.transport == StreamTransport::NativeUdp && ms.entry.ownerDevice == caller) {
            return true;
        }
    }
    return false;
}

} // namespace

void LegacyScreenBridge::syncFromStreams(const std::vector<ManagedStream>& streams,
                                         AppSessionState& apps) noexcept {
    bool pictureFound = false;
    bool soundFound = false;

    if (picture_.kind == Place::Kind::Device) {
        for (const ManagedStream& ms : streams) {
            if (ms.entry.transport == StreamTransport::NativeUdp &&
                ms.entry.ownerDevice == picture_.ref && ms.entry.hasVideo) {
                pictureFound = true;
                break;
            }
        }
    } else if (picture_.kind == Place::Kind::Cast) {
        if (const ManagedStream* castStream = findCastManaged(streams, picture_.ref)) {
            pictureFound = true;
            castSender_ = castStream->entry.ownerDevice;
        }
    }

    if (!pictureFound) {
        picture_ = {};
        castSender_ = 0U;
        if (const ManagedStream* castStream = findAnyCastManaged(streams)) {
            picture_ = {Place::Kind::Cast, castStream->entry.castRef};
            castSender_ = castStream->entry.ownerDevice;
        } else {
            for (const ManagedStream& ms : streams) {
                if (ms.entry.transport == StreamTransport::NativeUdp && ms.entry.hasVideo) {
                    picture_ = {Place::Kind::Device, ms.entry.ownerDevice};
                    break;
                }
            }
        }
    }

    if (sound_.kind == Place::Kind::Device) {
        for (const ManagedStream& ms : streams) {
            if (ms.entry.transport == StreamTransport::NativeUdp &&
                ms.entry.ownerDevice == sound_.ref && ms.entry.hasAudio) {
                soundFound = true;
                break;
            }
        }
    } else if (sound_.kind == Place::Kind::Cast) {
        if (const ManagedStream* castStream = findCastManaged(streams, sound_.ref)) {
            soundFound = castAudioEnabledForRoute(castStream->entry.audioRoute);
        }
    }

    if (!soundFound) {
        sound_ = {};
        if (picture_.kind == Place::Kind::Cast) {
            if (const ManagedStream* cs = findCastManaged(streams, picture_.ref);
                cs != nullptr && castAudioEnabledForRoute(cs->entry.audioRoute)) {
                sound_ = picture_;
                route_ = {SoundRouteKind::Picture, 0U};
            }
        } else if (picture_.kind == Place::Kind::Device) {
            for (const ManagedStream& ms : streams) {
                if (ms.entry.transport == StreamTransport::NativeUdp &&
                    ms.entry.ownerDevice == picture_.ref && ms.entry.hasAudio) {
                    sound_ = picture_;
                    route_ = {SoundRouteKind::Picture, 0U};
                    break;
                }
            }
        } else {
            for (const ManagedStream& ms : streams) {
                if (ms.entry.transport == StreamTransport::NativeUdp && ms.entry.hasAudio) {
                    sound_ = {Place::Kind::Device, ms.entry.ownerDevice};
                    route_ = {SoundRouteKind::Device, ms.entry.ownerDevice};
                    break;
                }
            }
        }
    }

    if (streams.empty()) {
        clearAll();
        apps.clearDesktopIfIdle();
    }
}

DomainEffects LegacyScreenBridge::onHostScreenChanged(LegacyBridgeContext& ctx,
                                                      uint32_t freshStreamId) {
    DomainEffects effects;
    if (picture_.kind != Place::Kind::Device) { return effects; }
    const bool soundPlays = ctx.caps.hostSoundAvailable && !ctx.soundFailed;

    for (size_t i = 0U; i < ctx.streams.size(); ++i) {
        ManagedStream& ms = ctx.streams[i];
        StreamEntry& s = ms.entry;
        if (s.transport != StreamTransport::NativeUdp || s.ownerDevice != picture_.ref ||
            !s.hasVideo || !ms.legacyManaged) {
            continue;
        }
        const bool isVirt =
            s.displayKind == DisplaySourceKind::Virtual ||
            DisplayCatalog::useVirtualEnvelopeFor(ctx.caps, s.quickSettings.displayStrategy);
        const HostScreen env =
            ctx.displays.envelopeForDisplay(ctx.caps, s.displaySourceId, isVirt);
        ViewerDescriptor effViewer;
        const std::optional<StreamParams> next =
            resolveStreamParams(ctx.caps, soundPlays, env, s.baseViewer, s.quickSettings, true,
                                s.hasAudio, isVirt, &effViewer);
        if (next && next->video == s.params.video) { return effects; }

        if (!next || !next->video || freshStreamId == 0U) {
            ctx.eraseStream(i, EndReason::EncoderFailed, /*recordForOwner=*/true, effects);
            syncFromStreams(ctx.streams, ctx.apps);
            ctx.bumpEpoch();
            return effects;
        }

        const uint32_t oldId = s.streamId;
        DomainEffect endEff;
        endEff.kind = DomainEffectKind::CloseNativeLane;
        endEff.streamId = oldId;
        endEff.device = s.ownerDevice;
        endEff.reason = EndReason::Restarted;
        effects.push_back(endEff);

        s.streamId = freshStreamId;
        s.params = *next;
        if (next->audioChannels > 0U) { s.audioChannels = next->audioChannels; }
        s.encodeKey = makeEncodeProfileKey(s.displayKey, *next->video, s.quickSettings);
        ms.effectiveViewer = effViewer;
        ms.shape = next->video;

        DomainEffect openEff;
        openEff.kind = DomainEffectKind::ReplaceNativeLane;
        openEff.streamId = freshStreamId;
        openEff.replacesStreamId = oldId;
        openEff.device = s.ownerDevice;
        openEff.params = s.params;
        openEff.quickSettings = s.quickSettings;
        openEff.viewerSalt = ms.viewerSalt;
        effects.push_back(openEff);

        ctx.bumpEpoch();
        return effects;
    }
    return effects;
}

DomainLegacyPutOutcome LegacyScreenBridge::cmdLegacyPut(
    LegacyBridgeContext& ctx, DeviceRef caller, std::string_view callerDeviceId,
    std::string_view callerDeviceName, DeviceRole callerRole, const ScreenPut& write,
    uint32_t freshStreamId, uint64_t nowUs, uint32_t freshCastStreamId) {
    DomainLegacyPutOutcome out;
    ManagedStream* own = nullptr;
    for (ManagedStream& ms : ctx.streams) {
        if (ms.entry.transport == StreamTransport::NativeUdp && ms.entry.ownerDevice == caller) {
            own = &ms;
            break;
        }
    }

    const bool asksForSelf = write.video == PictureTarget::Self || write.audio == SoundTarget::Self;
    if (asksForSelf && !write.viewer && (own == nullptr || own->entry.streamId != write.keep)) {
        out.result = PutResult::ViewerNeeded;
        return out;
    }
    if (write.app && !ctx.apps.isInstalled(*write.app)) {
        out.result = PutResult::UnknownApp;
        return out;
    }
    if (write.video == PictureTarget::Cast && write.cast == 0U) {
        out.result = PutResult::UnknownTarget;
        return out;
    }
    if (!write.app && !ctx.apps.currentApp()) { return out; }

    Place nextPicture = picture_;
    if (write.video) {
        switch (*write.video) {
        case PictureTarget::None:
            nextPicture = {};
            break;
        case PictureTarget::Self:
            nextPicture = {Place::Kind::Device, caller};
            break;
        case PictureTarget::Cast:
            nextPicture = {Place::Kind::Cast, write.cast};
            break;
        }
    }
    const SoundRoute nextRoute = write.audio ? routeAfterWrite(*write.audio, caller, nextPicture)
                                             : routeWithPictureAt(route_, nextPicture);
    const Place rawNextSound = ::satellite::screen::soundPlace(nextRoute, nextPicture);

    const bool failedBefore = ctx.soundFailed;
    const bool bringsPicture = nextPicture.kind != Place::Kind::None && nextPicture != picture_;
    const bool asks = write.audio ? *write.audio != SoundTarget::None
                                  : bringsPicture && nextRoute.kind == SoundRouteKind::Picture;
    if (asks && ctx.caps.hostSoundAvailable) { ctx.soundFailed = false; }
    const bool soundPlays = ctx.caps.hostSoundAvailable && !ctx.soundFailed;

    const bool callerPicture = nextPicture.isDevice(caller);
    const bool callerSound = rawNextSound.isDevice(caller);

    std::optional<DisplayStrategyPreference> effectiveDisplayPref;
    if (write.quickSettings && write.quickSettings->displayStrategy) {
        effectiveDisplayPref = write.quickSettings->displayStrategy;
    } else if (!write.viewer && own != nullptr) {
        effectiveDisplayPref = own->entry.quickSettings.displayStrategy;
    }
    const bool preferVirt =
        (own != nullptr && own->entry.displayKind == DisplaySourceKind::Virtual) ||
        DisplayCatalog::useVirtualEnvelopeFor(ctx.caps, effectiveDisplayPref);
    const std::string primaryId = ctx.displays.primaryPhysicalDisplayId(ctx.caps);
    const std::string legacyDisplayId =
        (own != nullptr && !own->entry.displaySourceId.empty())
            ? own->entry.displaySourceId
            : (primaryId.empty() ? std::string("primary") : primaryId);
    const HostScreen env = ctx.displays.envelopeForDisplay(ctx.caps, legacyDisplayId, preferVirt);

    const bool matchesOwnId = own != nullptr &&
                              (!write.viewer || (own->entry.streamId == write.keep &&
                                                 write.viewer->port == own->entry.baseViewer.port &&
                                                 write.viewer->salt == own->entry.baseViewer.salt));
    const bool canKeepWithoutQs =
        matchesOwnId && (!callerPicture || own->entry.params.video.has_value() || [&] {
            const auto gains = pickVideo(own->effectiveViewer, env);
            return gains.has_value() && (!own->shape || *own->shape == *gains);
        }());

    bool needNewStream = false;
    bool liveUpdate = false;
    StreamParams plannedParams{};
    ViewerDescriptor plannedBaseViewer{};
    ViewerDescriptor plannedEffViewer{};
    QuickSettings plannedQs{};

    if ((callerPicture || callerSound) && matchesOwnId && write.quickSettings &&
        (write.keep == own->entry.streamId ||
         (write.keep == 0U && !write.viewer && !write.video && !write.audio && !write.app))) {
        plannedBaseViewer = own->entry.baseViewer;
        plannedQs = mergeQuickSettings(own->entry.quickSettings, *write.quickSettings);
        const auto resolved =
            resolveStreamParams(ctx.caps, soundPlays, env, plannedBaseViewer, plannedQs,
                                callerPicture, callerSound, preferVirt, &plannedEffViewer);
        if (!resolved || (callerPicture && !resolved->video) ||
            (!callerPicture && callerSound && resolved->audioChannels == 0U)) {
            ctx.soundFailed = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
        plannedParams = *resolved;
        const bool codecOrChromaChanged =
            callerPicture && own->entry.params.video &&
            (plannedParams.video->codec != own->entry.params.video->codec ||
             plannedParams.video->chroma != own->entry.params.video->chroma);
        const bool audioChChanged = callerSound && own->entry.hasAudio &&
                                    plannedParams.audioChannels != own->entry.params.audioChannels;
        const bool shapeDiffersOnGain = callerPicture && !own->entry.params.video && own->shape &&
                                        *own->shape != *plannedParams.video;
        if ((codecOrChromaChanged && !plannedBaseViewer.liveCodecSwitch) ||
            (audioChChanged && !plannedBaseViewer.liveAudioSwitch) || shapeDiffersOnGain) {
            needNewStream = true;
        } else {
            liveUpdate = true;
        }
    } else if ((callerPicture || callerSound) && !canKeepWithoutQs) {
        if (!write.viewer && own == nullptr) {
            ctx.soundFailed = failedBefore;
            out.result = PutResult::ViewerNeeded;
            return out;
        }
        plannedBaseViewer = write.viewer ? *write.viewer : own->entry.baseViewer;
        if (plannedBaseViewer.port == 0U) {
            ctx.soundFailed = failedBefore;
            out.result = PutResult::ViewerNeeded;
            return out;
        }
        const QuickSettings baseQs = write.viewer ? QuickSettings{} : own->entry.quickSettings;
        plannedQs = write.quickSettings ? mergeQuickSettings(baseQs, *write.quickSettings) : baseQs;
        const auto resolved =
            resolveStreamParams(ctx.caps, soundPlays, env, plannedBaseViewer, plannedQs,
                                callerPicture, callerSound, preferVirt, &plannedEffViewer);
        if (!resolved || (callerPicture && !resolved->video) ||
            (!callerPicture && callerSound && resolved->audioChannels == 0U)) {
            ctx.soundFailed = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
        plannedParams = *resolved;
        needNewStream = true;
    } else if (callerSound && !callerPicture && own != nullptr) {
        if (resolvedAudioChannels(ctx.caps, soundPlays, own->effectiveViewer) == 0U) {
            ctx.soundFailed = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
    }

    Place nextSound{};
    if (soundPlays && rawNextSound.kind != Place::Kind::None) {
        if (rawNextSound.kind == Place::Kind::Cast) {
            nextSound = rawNextSound;
        } else if (rawNextSound.ref == caller && (needNewStream || liveUpdate)) {
            if (resolvedAudioChannels(ctx.caps, soundPlays, plannedEffViewer) > 0U) {
                nextSound = rawNextSound;
            }
        } else {
            for (const ManagedStream& ms : ctx.streams) {
                if (ms.entry.transport == StreamTransport::NativeUdp &&
                    ms.entry.ownerDevice == rawNextSound.ref) {
                    if (resolvedAudioChannels(ctx.caps, soundPlays, ms.effectiveViewer) > 0U) {
                        nextSound = rawNextSound;
                    }
                    break;
                }
            }
        }
    }

    const bool callerViewedBefore = own != nullptr || castSender_ == caller;

    // 1. Evict legacy-managed native streams that no longer hold picture or sound.
    for (size_t i = ctx.streams.size(); i-- > 0U;) {
        const ManagedStream& ms = ctx.streams[i];
        const StreamEntry& s = ms.entry;
        if (s.transport != StreamTransport::NativeUdp || !ms.legacyManaged) { continue; }
        const bool keepsPic = nextPicture.isDevice(s.ownerDevice);
        const bool keepsSnd = nextSound.isDevice(s.ownerDevice);
        if (!keepsPic && !keepsSnd) {
            EndReason reason = EndReason::Stopped;
            if (s.ownerDevice != caller) {
                const Place& targetPlace =
                    picture_.isDevice(s.ownerDevice) ? nextPicture : nextSound;
                reason = targetPlace.kind != Place::Kind::None ? EndReason::TakenOver
                                                               : EndReason::Stopped;
            }
            ctx.eraseStream(i, reason, /*recordForOwner=*/s.ownerDevice != caller, out.effects);
        }
    }

    // 2. Move Cast (first-class CastWebRtc stream in streams_).
    const bool castSoundBefore = sound_.kind == Place::Kind::Cast;
    const bool castSoundAfter = nextSound.kind == Place::Kind::Cast;
    if (picture_.kind == Place::Kind::Cast && picture_ != nextPicture) {
        const EndReason castReason =
            nextPicture.kind == Place::Kind::None ? EndReason::Stopped : EndReason::TakenOver;
        for (size_t i = ctx.streams.size(); i-- > 0U;) {
            if (ctx.streams[i].entry.transport == StreamTransport::CastWebRtc &&
                ctx.streams[i].entry.castRef == picture_.ref) {
                const bool recOwner = ctx.streams[i].entry.ownerDevice != caller;
                ctx.eraseStream(i, castReason, recOwner, out.effects);
            }
        }
        castSender_ = 0U;
    }
    if (nextPicture.kind == Place::Kind::Cast) {
        if (picture_ != nextPicture) {
            const std::string castDisp = primaryId.empty() ? std::string("primary") : primaryId;
            ctx.displays.ensureDisplayAttached(
                castDisp, DisplaySourceKind::Physical, ctx.caps.physicalEnvelope.width,
                ctx.caps.physicalEnvelope.height, ctx.caps.physicalEnvelope.refreshHz,
                ctx.caps.physicalEnvelope.hdr10);
            uint32_t castStreamId = (freshCastStreamId != 0U && freshCastStreamId != freshStreamId)
                                        ? freshCastStreamId
                                        : freshStreamId;
            if (needNewStream && castStreamId == freshStreamId) {
                castStreamId = freshStreamId ^ 0x4000'0000U;
                while (castStreamId == 0U || castStreamId == freshStreamId ||
                       hasStreamId(ctx.streams, castStreamId)) {
                    ++castStreamId;
                }
            }
            ManagedStream castMs;
            StreamEntry& castEntry = castMs.entry;
            castEntry.streamId = castStreamId;
            castEntry.ownerDevice = caller;
            castEntry.ownerDeviceId = std::string(callerDeviceId);
            castEntry.ownerDeviceName = std::string(callerDeviceName);
            castEntry.ownerRole = callerRole;
            castEntry.transport = StreamTransport::CastWebRtc;
            castEntry.state = StreamLifecycleState::Live;
            castEntry.displaySourceId = castDisp;
            castEntry.displayKey = displayKeyFromId(castDisp);
            castEntry.displayKind = DisplaySourceKind::Physical;
            castEntry.hasVideo = true;
            castEntry.hasAudio = castSoundAfter;
            castEntry.castRef = nextPicture.ref;
            castEntry.inputPolicy = StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
            castEntry.prePanicMode = InputControlMode::ViewOnly;
            castEntry.audioRoute =
                castSoundAfter ? AudioRouteMode::WithStream : AudioRouteMode::Off;
            castEntry.createdAtUs = nowUs;
            castMs.legacyManaged = true;
            ctx.streams.push_back(std::move(castMs));
            castSender_ = caller;

            DomainEffect sc;
            sc.kind = DomainEffectKind::StartCast;
            sc.streamId = castStreamId;
            sc.cast = nextPicture.ref;
            sc.device = caller;
            sc.sound = castSoundAfter;
            if (const DisplaySourceState* d = ctx.displays.find(castDisp)) {
                sc.viewerCount = std::max<uint32_t>(d->attachCount, 1U);
            }
            out.effects.push_back(sc);
        } else if (castSoundBefore != castSoundAfter) {
            for (ManagedStream& ms : ctx.streams) {
                if (ms.entry.transport == StreamTransport::CastWebRtc &&
                    ms.entry.castRef == nextPicture.ref) {
                    ms.entry.hasAudio = castSoundAfter;
                    ms.entry.audioRoute =
                        castSoundAfter ? AudioRouteMode::WithStream : AudioRouteMode::Off;
                }
            }
            DomainEffect cs;
            cs.kind = DomainEffectKind::SetCastSound;
            cs.cast = nextPicture.ref;
            cs.sound = castSoundAfter;
            out.effects.push_back(cs);
        }
    }

    // 3. Create / replace / live-update caller's native stream.
    if (needNewStream) {
        uint32_t replacesId = 0U;
        for (size_t i = ctx.streams.size(); i-- > 0U;) {
            if (ctx.streams[i].entry.transport == StreamTransport::NativeUdp &&
                ctx.streams[i].entry.ownerDevice == caller) {
                replacesId = ctx.streams[i].entry.streamId;
                ctx.eraseStream(i, EndReason::Restarted, /*recordForOwner=*/false, out.effects);
            }
        }
        std::string dispId;
        const DisplaySourceKind dispKind = DisplaySourceKind::Physical;
        if (callerPicture) {
            dispId = primaryId.empty() ? std::string("primary") : primaryId;
            ctx.displays.ensureDisplayAttached(dispId, dispKind, ctx.caps.physicalEnvelope.width,
                                               ctx.caps.physicalEnvelope.height,
                                               ctx.caps.physicalEnvelope.refreshHz,
                                               ctx.caps.physicalEnvelope.hdr10);
        }
        ManagedStream ms;
        StreamEntry& entry = ms.entry;
        entry.streamId = freshStreamId;
        entry.ownerDevice = caller;
        entry.ownerDeviceId = std::string(callerDeviceId);
        entry.ownerDeviceName = std::string(callerDeviceName);
        entry.ownerRole = callerRole;
        entry.transport = StreamTransport::NativeUdp;
        entry.state = StreamLifecycleState::Live;
        entry.displaySourceId = dispId;
        entry.displayKey = dispId.empty() ? 0U : displayKeyFromId(dispId);
        entry.displayKind = dispKind;
        entry.hasVideo = callerPicture;
        entry.hasAudio = callerSound && plannedParams.audioChannels > 0U;
        entry.inputPolicy = ctx.governance.defaultInputPolicyFor(ctx.caps, callerRole);
        entry.prePanicMode = entry.inputPolicy.mode;
        entry.audioRoute =
            callerSound ? (callerPicture ? AudioRouteMode::WithStream : AudioRouteMode::DeviceOnly)
                        : AudioRouteMode::Off;
        entry.audioChannels = plannedParams.audioChannels > 0U ? plannedParams.audioChannels : 2U;
        entry.app = write.app ? write.app : ctx.apps.currentApp();
        entry.params = plannedParams;
        entry.baseViewer = plannedBaseViewer;
        entry.quickSettings = plannedQs;
        if (plannedParams.video) {
            entry.encodeKey =
                makeEncodeProfileKey(entry.displayKey, *plannedParams.video, plannedQs);
        }
        entry.createdAtUs = nowUs;
        ms.effectiveViewer = plannedEffViewer;
        ms.shape = plannedParams.video;
        ms.viewerSalt = plannedBaseViewer.salt;
        ms.legacyManaged = true;

        DomainEffect makeEff;
        makeEff.kind = replacesId != 0U ? DomainEffectKind::ReplaceNativeLane
                                        : DomainEffectKind::OpenNativeLane;
        makeEff.streamId = freshStreamId;
        makeEff.replacesStreamId = replacesId;
        makeEff.device = caller;
        makeEff.params = entry.params;
        makeEff.quickSettings = entry.quickSettings;
        makeEff.viewerSalt = plannedBaseViewer.salt;
        ctx.streams.push_back(std::move(ms));
        out.effects.push_back(std::move(makeEff));
    } else if (liveUpdate) {
        for (ManagedStream& ms : ctx.streams) {
            StreamEntry& s = ms.entry;
            if (s.transport == StreamTransport::NativeUdp && s.ownerDevice == caller) {
                s.quickSettings = plannedQs;
                ms.effectiveViewer = plannedEffViewer;
                if (s.params.video && plannedParams.video &&
                    *plannedParams.video != *s.params.video) {
                    s.params.video = plannedParams.video;
                    ms.shape = plannedParams.video;
                    s.encodeKey =
                        makeEncodeProfileKey(s.displayKey, *plannedParams.video, s.quickSettings);
                    DomainEffect upd;
                    upd.kind = DomainEffectKind::UpdateNativeLanePicture;
                    upd.streamId = s.streamId;
                    upd.device = s.ownerDevice;
                    upd.params = s.params;
                    upd.quickSettings = s.quickSettings;
                    out.effects.push_back(upd);
                }
                if (write.quickSettings && (write.quickSettings->maxBitrateKbps.has_value() ||
                                            write.quickSettings->pacingMode.has_value())) {
                    DomainEffect tune;
                    tune.kind = DomainEffectKind::UpdateNativeLaneRateTuning;
                    tune.streamId = s.streamId;
                    tune.device = s.ownerDevice;
                    tune.quickSettings = s.quickSettings;
                    out.effects.push_back(tune);
                }
                break;
            }
        }
    }

    // 4. Adjust picture/sound attachment on all remaining legacy-managed native streams.
    for (ManagedStream& ms : ctx.streams) {
        StreamEntry& s = ms.entry;
        if (s.transport != StreamTransport::NativeUdp || !ms.legacyManaged) { continue; }
        const bool wantPic = nextPicture.isDevice(s.ownerDevice);
        const uint8_t wantCh = nextSound.isDevice(s.ownerDevice)
                                   ? resolvedAudioChannels(ctx.caps, soundPlays, ms.effectiveViewer)
                                   : 0U;

        if (wantPic != s.params.video.has_value()) {
            if (!ms.shape) { ms.shape = pickVideo(ms.effectiveViewer, env); }
            s.params.video = wantPic ? ms.shape : std::nullopt;
            s.hasVideo = wantPic;
            if (wantPic && s.displaySourceId.empty()) {
                s.displaySourceId = primaryId.empty() ? std::string("primary") : primaryId;
                s.displayKey = displayKeyFromId(s.displaySourceId);
                ctx.displays.ensureDisplayAttached(
                    s.displaySourceId, DisplaySourceKind::Physical, ctx.caps.physicalEnvelope.width,
                    ctx.caps.physicalEnvelope.height, ctx.caps.physicalEnvelope.refreshHz,
                    ctx.caps.physicalEnvelope.hdr10);
            } else if (!wantPic && !s.displaySourceId.empty()) {
                ctx.displays.detachDisplayAndMaybeGc(ctx.caps, s.displaySourceId, out.effects);
                s.displaySourceId.clear();
                s.displayKey = 0U;
            }
            DomainEffect eff;
            eff.kind = DomainEffectKind::UpdateNativeLanePicture;
            eff.streamId = s.streamId;
            eff.device = s.ownerDevice;
            eff.params = s.params;
            eff.quickSettings = s.quickSettings;
            out.effects.push_back(eff);
        }
        if (wantCh != s.params.audioChannels) {
            s.params.audioChannels = wantCh;
            s.hasAudio = wantCh > 0U;
            if (wantCh > 0U) { s.audioChannels = wantCh; }
            s.audioRoute =
                wantCh > 0U ? (s.hasVideo ? AudioRouteMode::WithStream : AudioRouteMode::DeviceOnly)
                            : AudioRouteMode::Off;
            DomainEffect eff;
            eff.kind = DomainEffectKind::UpdateNativeLaneSound;
            eff.streamId = s.streamId;
            eff.device = s.ownerDevice;
            eff.sound = wantCh > 0U;
            eff.params = s.params;
            out.effects.push_back(eff);
        }
    }

    picture_ = nextPicture;
    route_ = nextRoute;
    sound_ = nextSound;

    const bool callerViewsNow = hasNativeStreamFor(ctx.streams, caller) || castSender_ == caller;
    if (callerViewedBefore || callerViewsNow) { ctx.ended.clearForDevice(caller); }
    if (write.app) { ctx.apps.makeCurrentApp(*write.app, nowUs, out.effects); }
    if (picture_.kind == Place::Kind::None && sound_.kind == Place::Kind::None &&
        ctx.streams.empty()) {
        ctx.apps.clearDesktopIfIdle();
    }

    const bool onlyRateTuning =
        write.quickSettings && isRateTuningOnly(*write.quickSettings) && !write.app &&
        !write.video && !write.audio && !needNewStream &&
        std::all_of(out.effects.begin(), out.effects.end(), [](const DomainEffect& e) {
            return e.kind == DomainEffectKind::UpdateNativeLaneRateTuning;
        });
    if (!onlyRateTuning) { ctx.bumpEpoch(); }

    out.result = PutResult::Ok;
    out.asksForSound = asks;
    return out;
}

} // namespace satellite::screen
