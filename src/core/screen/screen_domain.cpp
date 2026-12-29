// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/screen_domain.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

namespace {

constexpr uint64_t START_WAIT_US = 120'000'000ULL;
constexpr uint64_t ENDED_FOR_US = 600'000'000ULL;

bool inputModeRankAtMost(InputControlMode target, InputControlMode current) noexcept {
    return static_cast<uint8_t>(target) <= static_cast<uint8_t>(current);
}

EncodeProfileKey makeProfileKey(uint32_t displayKey, const VideoParams& video,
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

bool wantsAudioFromRoute(AudioRouteMode route) noexcept {
    return route != AudioRouteMode::Off && route != AudioRouteMode::PcOnly;
}

} // namespace

ScreenDomain::ScreenDomain(ScreenEpoch& epoch, uint64_t closeWaitUs) noexcept
    : epoch_(epoch), closeWaitUs_(closeWaitUs) {
    apps_[DESKTOP_APP] = {true, true};
}

void ScreenDomain::setCapabilities(const HostCapabilitiesState& caps) noexcept {
    caps_ = caps;
    caps_.maxVirtualDisplays =
        std::clamp<uint32_t>(caps.maxVirtualDisplays, 0U, HARD_MAX_VIRTUAL_DISPLAYS);
}

void ScreenDomain::syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical) {
    std::vector<DisplaySourceState> next;
    next.reserve(std::min<size_t>(MAX_DISPLAY_SOURCES, physical.size() + displays_.size()));

    size_t idx = 0U;
    for (const DisplayDescriptor& d : physical) {
        if (d.isVirtual || d.id.empty()) continue;
        if (next.size() >= MAX_DISPLAY_SOURCES) break;
        DisplaySourceState s;
        s.sourceId = d.id;
        s.displayKey = displayKeyFromId(d.id);
        s.kind = DisplaySourceKind::Physical;
        s.label = d.label.empty() ? ("Display " + std::to_string(++idx)) : d.label;
        s.friendlyName = d.friendlyName.empty() ? s.label : d.friendlyName;
        s.width = d.width;
        s.height = d.height;
        s.refreshHz = d.refreshHz > 0U ? d.refreshHz : 60U;
        s.hdr10 = d.hdr10;
        s.primary = d.primary;
        if (const DisplaySourceState* prev = findDisplay(d.id)) {
            s.attachCount = prev->attachCount;
        }
        next.push_back(std::move(s));
    }

    // Preserve active virtual displays; never keep 0-attach orphans.
    for (const DisplaySourceState& prev : displays_) {
        if (prev.kind != DisplaySourceKind::Virtual) continue;
        if (prev.attachCount == 0U && prev.virtualLeaseId == 0ULL) continue;
        if (next.size() >= MAX_DISPLAY_SOURCES) break;
        next.push_back(prev);
    }

    displays_ = std::move(next);
}

bool ScreenDomain::useVirtualEnvelopeFor(
    std::optional<DisplayStrategyPreference> pref) const noexcept {
    // Owner pinning PhysicalMirror always wins over client preference (D-103).
    if (caps_.configuredDisplayStrategy == DisplayStrategy::PhysicalMirror) { return false; }
    if (pref == DisplayStrategyPreference::Physical) { return false; }
    if (pref == DisplayStrategyPreference::Virtual) {
        return caps_.virtualDisplayPoolReady ||
               isVirtualDisplayStrategy(caps_.activeDisplayStrategy);
    }
    return isVirtualDisplayStrategy(caps_.activeDisplayStrategy);
}

HostScreen ScreenDomain::envelopeForDisplay(std::string_view displayId,
                                            bool forVirtual) const noexcept {
    if (forVirtual) {
        HostScreen env =
            caps_.virtualEnvelope.encoderCount > 0U ? caps_.virtualEnvelope : caps_.rawHostScreen;
        if (!isVirtualDisplayStrategy(env.displayMode)) {
            env.displayMode = DisplayStrategy::VirtualCapture;
        }
        env.matchClientMode = caps_.matchClientMode;
        env.hdrMode = caps_.hdrMode;
        return env;
    }

    HostScreen env =
        caps_.physicalEnvelope.encoderCount > 0U ? caps_.physicalEnvelope : caps_.rawHostScreen;
    env.displayMode = DisplayStrategy::PhysicalMirror;
    env.matchClientMode = false;
    env.hdrMode = caps_.hdrMode;

    if (!displayId.empty()) {
        if (const DisplaySourceState* disp = findDisplay(displayId)) {
            if (disp->kind == DisplaySourceKind::Physical && disp->width > 0U &&
                disp->height > 0U) {
                env.width = disp->width;
                env.height = disp->height;
                env.refreshHz = disp->refreshHz > 0U ? disp->refreshHz : env.refreshHz;
                env.hdr10 = disp->hdr10;
            }
        }
    }
    return env;
}

void ScreenDomain::updateHostScreenInPlace(const HostScreen& physicalHost,
                                           const HostScreen& virtualHost) noexcept {
    caps_.physicalEnvelope = physicalHost;
    caps_.virtualEnvelope = virtualHost;
    if (caps_.rawHostScreen.encoderCount == 0U) caps_.rawHostScreen = physicalHost;
}

DomainEffects ScreenDomain::onHostScreenChanged(const HostScreen& physicalHost,
                                                const HostScreen& virtualHost,
                                                uint32_t freshStreamId) {
    DomainEffects effects;
    caps_.physicalEnvelope = physicalHost;
    caps_.virtualEnvelope = virtualHost;
    if (caps_.rawHostScreen.encoderCount == 0U) caps_.rawHostScreen = physicalHost;

    // Re-evaluate legacy active native picture stream if its negotiated video no longer fits.
    if (legacyPicture_.kind != Place::Kind::Device) return effects;
    for (size_t i = 0U; i < streams_.size(); ++i) {
        StreamEntry& s = streams_[i];
        InternalStreamMeta* m = findMetaMut(s.streamId);
        if (s.transport != StreamTransport::NativeUdp || s.ownerDevice != legacyPicture_.ref ||
            !s.hasVideo || m == nullptr || !m->legacyManaged) {
            continue;
        }
        const bool isVirt = s.displayKind == DisplaySourceKind::Virtual ||
                            useVirtualEnvelopeFor(s.quickSettings.displayStrategy);
        const HostScreen env = envelopeForDisplay(s.displaySourceId, isVirt);
        ViewerDescriptor effViewer;
        const std::optional<StreamParams> next =
            resolveParams(env, s.baseViewer, s.quickSettings, true, s.hasAudio, isVirt, &effViewer);
        if (next && next->video == s.params.video) return effects;

        if (!next || !next->video || freshStreamId == 0U) {
            eraseStreamInternal(i, EndReason::EncoderFailed, /*recordForOwner=*/true, effects);
            syncLegacyPlacesFromStreams();
            bumpEpochAndStampEnded();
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
        if (next->audioChannels > 0U) s.audioChannels = next->audioChannels;
        s.encodeKey = makeProfileKey(s.displayKey, *next->video, s.quickSettings);
        m->streamId = freshStreamId;
        m->effectiveViewer = effViewer;
        m->shape = next->video;

        DomainEffect openEff;
        openEff.kind = DomainEffectKind::ReplaceNativeLane;
        openEff.streamId = freshStreamId;
        openEff.replacesStreamId = oldId;
        openEff.device = s.ownerDevice;
        openEff.params = s.params;
        openEff.quickSettings = s.quickSettings;
        openEff.viewerSalt = m->viewerSalt;
        effects.push_back(openEff);

        bumpEpochAndStampEnded();
        return effects;
    }
    return effects;
}

DisplaySourceState* ScreenDomain::findDisplayMut(std::string_view sourceId) noexcept {
    for (DisplaySourceState& d : displays_) {
        if (d.sourceId == sourceId) return &d;
    }
    return nullptr;
}

const DisplaySourceState* ScreenDomain::findDisplay(std::string_view sourceId) const noexcept {
    for (const DisplaySourceState& d : displays_) {
        if (d.sourceId == sourceId) return &d;
    }
    return nullptr;
}

StreamEntry* ScreenDomain::findStreamMut(uint32_t streamId) noexcept {
    for (StreamEntry& s : streams_) {
        if (s.streamId == streamId) return &s;
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findStream(uint32_t streamId) const noexcept {
    for (const StreamEntry& s : streams_) {
        if (s.streamId == streamId) return &s;
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findDevicePrimaryStream(DeviceRef device) const noexcept {
    for (const StreamEntry& s : streams_) {
        if (s.ownerDevice == device && s.transport == StreamTransport::NativeUdp) return &s;
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findCastStream(CastRef castRef) const noexcept {
    for (const StreamEntry& s : streams_) {
        if (s.transport == StreamTransport::CastWebRtc && s.castRef == castRef) return &s;
    }
    return nullptr;
}

const StreamEntry* ScreenDomain::findAnyCastStream() const noexcept {
    for (const StreamEntry& s : streams_) {
        if (s.transport == StreamTransport::CastWebRtc) return &s;
    }
    return nullptr;
}

ScreenDomain::InternalStreamMeta* ScreenDomain::findMetaMut(uint32_t streamId) noexcept {
    for (InternalStreamMeta& m : meta_) {
        if (m.streamId == streamId) return &m;
    }
    return nullptr;
}

const ScreenDomain::InternalStreamMeta* ScreenDomain::findMeta(uint32_t streamId) const noexcept {
    for (const InternalStreamMeta& m : meta_) {
        if (m.streamId == streamId) return &m;
    }
    return nullptr;
}

std::string ScreenDomain::primaryPhysicalDisplayId() const {
    if (!caps_.preferredPhysicalDisplayId.empty()) {
        if (const DisplaySourceState* pref = findDisplay(caps_.preferredPhysicalDisplayId)) {
            if (pref->kind == DisplaySourceKind::Physical) return pref->sourceId;
        }
    }
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Physical && d.primary) return d.sourceId;
    }
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Physical) return d.sourceId;
    }
    return {};
}

std::string ScreenDomain::allocateOpaqueVirtualDisplayId() {
    // Opaque monotonic ID: never leaks deviceId, deviceName, or streamId (ERR-WIRE-06).
    return "virtual:disp-" + std::to_string(nextVirtualDisplaySeq_++);
}

uint32_t ScreenDomain::nextVirtualDisplayNumber() const noexcept {
    uint32_t count = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Virtual) ++count;
    }
    return count + 1U;
}

DisplaySourceState& ScreenDomain::ensureDisplayAttached(const std::string& sourceId,
                                                        DisplaySourceKind kind, uint32_t width,
                                                        uint32_t height, uint32_t refreshHz,
                                                        bool hdr10, bool* createdNew) {
    if (createdNew != nullptr) *createdNew = false;
    DisplaySourceState* disp = findDisplayMut(sourceId);
    if (disp == nullptr) {
        DisplaySourceState created;
        created.sourceId = sourceId;
        created.displayKey = displayKeyFromId(sourceId);
        created.kind = kind;
        // Privacy invariant (ERR-WIRE-06): ALWAYS generic "Virtual Display N" / "Display N".
        created.label = kind == DisplaySourceKind::Virtual
                            ? ("Virtual Display " + std::to_string(nextVirtualDisplayNumber()))
                            : ("Display " + std::to_string(displays_.size() + 1U));
        created.friendlyName = created.label;
        created.width = width > 0U ? width : 1920U;
        created.height = height > 0U ? height : 1080U;
        created.refreshHz = refreshHz > 0U ? refreshHz : 60U;
        created.hdr10 = hdr10;
        created.primary = displays_.empty() && kind == DisplaySourceKind::Physical;
        displays_.push_back(std::move(created));
        disp = &displays_.back();
        if (createdNew != nullptr) *createdNew = true;
    }
    ++disp->attachCount;
    return *disp;
}

void ScreenDomain::maybeEmitRestoreBeforeLastVirtualRelease(const DisplaySourceState& departing,
                                                            DomainEffects& effects) const {
    if (departing.kind != DisplaySourceKind::Virtual) return;
    uint32_t otherVirtual = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.sourceId == departing.sourceId) continue;
        if (d.kind == DisplaySourceKind::Virtual &&
            (d.attachCount > 0U || d.virtualLeaseId != 0U)) {
            ++otherVirtual;
        }
    }
    if (otherVirtual == 0U && caps_.physicalMonitorsBlanked) {
        DomainEffect restore;
        restore.kind = DomainEffectKind::RestorePhysicalMonitors;
        effects.push_back(restore);
    }
}

void ScreenDomain::detachDisplayAndMaybeGc(const std::string& sourceId, DomainEffects& effects,
                                           bool* releasedVirtual, uint64_t* releasedLeaseId) {
    if (releasedVirtual != nullptr) *releasedVirtual = false;
    if (releasedLeaseId != nullptr) *releasedLeaseId = 0ULL;
    if (sourceId.empty()) return;

    for (auto it = displays_.begin(); it != displays_.end(); ++it) {
        if (it->sourceId != sourceId) continue;
        if (it->attachCount > 0U) --it->attachCount;
        if (it->kind == DisplaySourceKind::Virtual && it->attachCount == 0U) {
            // SAT-P0-2 ordering law: restore blanked physical monitors STRICTLY BEFORE
            // releasing the last active virtual display!
            maybeEmitRestoreBeforeLastVirtualRelease(*it, effects);
            if (it->virtualLeaseId != 0ULL) {
                DomainEffect rel;
                rel.kind = DomainEffectKind::ReleaseVirtualDisplay;
                rel.displaySourceId = it->sourceId;
                rel.virtualLeaseId = it->virtualLeaseId;
                effects.push_back(rel);
                if (releasedVirtual != nullptr) *releasedVirtual = true;
                if (releasedLeaseId != nullptr) *releasedLeaseId = it->virtualLeaseId;
            }
            // MS-SAT-4C: immediate 0-attach virtual display GC (zero zombie display rows).
            displays_.erase(it);
        }
        return;
    }
}

void ScreenDomain::emitCastViewerCountNoticeIfNeeded(const std::string& displaySourceId,
                                                     bool joined, DomainEffects& effects) const {
    if (displaySourceId.empty()) return;
    const DisplaySourceState* disp = findDisplay(displaySourceId);
    const uint32_t count = disp != nullptr ? std::max<uint32_t>(disp->attachCount, 1U) : 1U;
    for (const StreamEntry& s : streams_) {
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

uint8_t ScreenDomain::resolvedAudioChannels(const ViewerDescriptor& effective) const noexcept {
    if (!soundPlays()) return 0U;
    const uint8_t picked = pickAudioChannels(effective);
    if (picked == 0U) return 0U;
    if (caps_.hostSoundMaxChannels > 0U) {
        const uint8_t capped = std::min(picked, caps_.hostSoundMaxChannels);
        if (capped >= 8U) return 8U;
        if (capped >= 6U) return 6U;
        if (capped >= 2U) return 2U;
        return capped;
    }
    return picked;
}

std::optional<StreamParams>
ScreenDomain::resolveParams(const HostScreen& env, const ViewerDescriptor& baseViewer,
                            const QuickSettings& qs, bool wantsVideo, bool wantsAudio,
                            bool virtualActive, ViewerDescriptor* outEffective) const noexcept {
    const ViewerDescriptor effective = applyQuickSettings(baseViewer, qs, virtualActive);
    if (outEffective != nullptr) *outEffective = effective;
    StreamParams out;
    out.cipher = pickCipher(effective, env);
    out.reportEveryFrames = pickReportEveryFrames(effective.link);
    out.viewerPort = effective.port;
    if (wantsVideo) {
        out.video = pickVideo(effective, env);
        if (!out.video.has_value()) return std::nullopt;
    }
    if (wantsAudio && soundPlays()) { out.audioChannels = resolvedAudioChannels(effective); }
    if (!out.video.has_value() && out.audioChannels == 0U) return std::nullopt;
    return out;
}

StreamInputPolicy ScreenDomain::defaultInputPolicyFor(DeviceRole role) const noexcept {
    if (role == DeviceRole::Admin) {
        return StreamInputPolicy::fromMode(InputControlMode::Interactive);
    }
    if (panicMutedGuests_) return StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
    return StreamInputPolicy::fromMode(caps_.autoApproveGuestGamepad ? InputControlMode::GamepadOnly
                                                                     : InputControlMode::ViewOnly);
}

void ScreenDomain::recordEnded(DeviceRef device, uint32_t streamId, EndReason reason,
                               EndedWhat what) {
    if (device != 0U) clearEndedForDevice(device);
    EndedEntry e;
    e.device = device;
    e.streamId = streamId;
    e.reason = reason;
    e.what = what;
    e.app = currentApp_;
    e.epoch = 0U; // stamped on next bumpEpochAndStampEnded()
    e.lapsesAtUs = 0ULL;
    endedEntries_.insert(endedEntries_.begin(), e);
    if (endedEntries_.size() > MAX_ENDED_RECORDS) endedEntries_.resize(MAX_ENDED_RECORDS);

    EndedStreamRecord pub;
    pub.streamId = streamId;
    pub.ownerDevice = device;
    pub.reason = reason;
    pub.what = what;
    pub.app = currentApp_;
    pub.epoch = epoch_.current();
    if (ended_.size() >= MAX_ENDED_RECORDS) ended_.erase(ended_.begin());
    ended_.push_back(pub);
}

void ScreenDomain::clearEndedForDevice(DeviceRef device) {
    if (device == 0U) return;
    std::erase_if(endedEntries_, [device](const EndedEntry& e) { return e.device == device; });
}

void ScreenDomain::eraseStreamInternal(size_t idx, EndReason reason, bool recordForOwner,
                                       DomainEffects& effects, bool* releasedVirtual,
                                       uint64_t* releasedLeaseId) {
    if (idx >= streams_.size()) return;
    const StreamEntry copy = streams_[idx];
    const uint32_t sid = copy.streamId;

    if (recordForOwner && copy.ownerDevice != 0U) {
        recordEnded(copy.ownerDevice, sid, reason,
                    copy.hasVideo ? EndedWhat::Picture : EndedWhat::Sound);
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
    std::erase_if(meta_, [sid](const InternalStreamMeta& m) { return m.streamId == sid; });

    if (copy.hasVideo && !copy.displaySourceId.empty()) {
        detachDisplayAndMaybeGc(copy.displaySourceId, effects, releasedVirtual, releasedLeaseId);
        if (copy.transport != StreamTransport::CastWebRtc) {
            emitCastViewerCountNoticeIfNeeded(copy.displaySourceId, /*joined=*/false, effects);
        }
    }
}

void ScreenDomain::makeCurrentApp(AppRef app, uint64_t nowUs, DomainEffects& effects) {
    const bool wasStarting = currentApp_ == app && appStarting_;
    const bool running = app < MAX_APPS && apps_[app].running;
    currentApp_ = app;
    appStarting_ = !running;
    if (running && app < MAX_APPS && closeState_[app] == AppCloseState::StillRunning) {
        closeState_[app] = AppCloseState::None;
    }
    if (app == DESKTOP_APP || (wasStarting && !running)) return;
    if (!running) startDeadlineUs_ = nowUs + START_WAIT_US;
    DomainEffect eff;
    eff.kind = running ? DomainEffectKind::BringAppForward : DomainEffectKind::StartApp;
    eff.app = app;
    effects.push_back(eff);
}

void ScreenDomain::handleAppExited(uint64_t nowUs, bool userClosed, DomainEffects& effects) {
    exitGracePending_ = false;
    exitGraceDeadlineUs_ = 0ULL;
    if (!userClosed && onGameExit_ == OnGameExit::Desktop) {
        currentApp_ = DESKTOP_APP;
        appStarting_ = false;
        return;
    }
    if (!userClosed && onGameExit_ == OnGameExit::Launcher && launcherApp_ &&
        *launcherApp_ < MAX_APPS && *launcherApp_ != DESKTOP_APP &&
        apps_[*launcherApp_].installed && currentApp_ != *launcherApp_) {
        makeCurrentApp(*launcherApp_, nowUs, effects);
        return;
    }

    // Co-watching continuity (MS-SAT-5): end streams associated with the exited app
    // (or legacy streams when app matches), preserving independent sibling virtual
    // desktop streams that are not viewing that app.
    const std::optional<AppRef> exitedApp = currentApp_;
    for (size_t i = streams_.size(); i-- > 0U;) {
        const StreamEntry& s = streams_[i];
        const InternalStreamMeta* m = findMeta(s.streamId);
        const bool tiedToApp = (m != nullptr && m->legacyManaged) || (s.app == exitedApp);
        if (tiedToApp) {
            eraseStreamInternal(i, EndReason::AppExited, /*recordForOwner=*/true, effects);
        }
    }
    syncLegacyPlacesFromStreams();
    if (streams_.empty()) {
        currentApp_.reset();
        appStarting_ = false;
    } else {
        currentApp_ = DESKTOP_APP;
        appStarting_ = false;
    }
}

void ScreenDomain::syncLegacyPlacesFromStreams() noexcept {
    // Reconcile legacy picture/sound/cast coordinates against live streams_ so there
    // is never drift between legacy GET /api/screen and v8 streams_.
    bool pictureFound = false;
    bool soundFound = false;

    if (legacyPicture_.kind == Place::Kind::Device) {
        for (const StreamEntry& s : streams_) {
            if (s.transport == StreamTransport::NativeUdp && s.ownerDevice == legacyPicture_.ref &&
                s.hasVideo) {
                pictureFound = true;
                break;
            }
        }
    } else if (legacyPicture_.kind == Place::Kind::Cast) {
        if (const StreamEntry* castStream = findCastStream(legacyPicture_.ref)) {
            pictureFound = true;
            legacyCastSender_ = castStream->ownerDevice;
        }
    }

    if (!pictureFound) {
        legacyPicture_ = {};
        legacyCastSender_ = 0U;
        if (const StreamEntry* castStream = findAnyCastStream()) {
            legacyPicture_ = {Place::Kind::Cast, castStream->castRef};
            legacyCastSender_ = castStream->ownerDevice;
        } else {
            for (const StreamEntry& s : streams_) {
                if (s.transport == StreamTransport::NativeUdp && s.hasVideo) {
                    legacyPicture_ = {Place::Kind::Device, s.ownerDevice};
                    break;
                }
            }
        }
    }

    if (legacySound_.kind == Place::Kind::Device) {
        for (const StreamEntry& s : streams_) {
            if (s.transport == StreamTransport::NativeUdp && s.ownerDevice == legacySound_.ref &&
                s.hasAudio) {
                soundFound = true;
                break;
            }
        }
    } else if (legacySound_.kind == Place::Kind::Cast) {
        if (const StreamEntry* castStream = findCastStream(legacySound_.ref)) {
            soundFound = castAudioEnabledForRoute(castStream->audioRoute);
        }
    }

    if (!soundFound) {
        legacySound_ = {};
        if (legacyPicture_.kind == Place::Kind::Cast) {
            if (const StreamEntry* cs = findCastStream(legacyPicture_.ref);
                cs != nullptr && castAudioEnabledForRoute(cs->audioRoute)) {
                legacySound_ = legacyPicture_;
                legacyRoute_ = {SoundRouteKind::Picture, 0U};
            }
        } else if (legacyPicture_.kind == Place::Kind::Device) {
            for (const StreamEntry& s : streams_) {
                if (s.transport == StreamTransport::NativeUdp &&
                    s.ownerDevice == legacyPicture_.ref && s.hasAudio) {
                    legacySound_ = legacyPicture_;
                    legacyRoute_ = {SoundRouteKind::Picture, 0U};
                    break;
                }
            }
        } else {
            for (const StreamEntry& s : streams_) {
                if (s.transport == StreamTransport::NativeUdp && s.hasAudio) {
                    legacySound_ = {Place::Kind::Device, s.ownerDevice};
                    legacyRoute_ = {SoundRouteKind::Device, s.ownerDevice};
                    break;
                }
            }
        }
    }

    if (streams_.empty()) {
        legacyPicture_ = {};
        legacySound_ = {};
        legacyRoute_ = {};
        legacyCastSender_ = 0U;
        if (currentApp_ == DESKTOP_APP) currentApp_.reset();
    }
}

void ScreenDomain::bumpEpochAndStampEnded() noexcept {
    const uint32_t ep = epoch_.move();
    for (EndedEntry& e : endedEntries_) {
        if (e.device != 0U && e.epoch == 0U) e.epoch = ep;
    }
    for (EndedStreamRecord& r : ended_) {
        if (r.epoch == 0U) r.epoch = ep;
    }
}

// ---- Protocol v8 Create / Patch / Delete ----

DomainCreateStreamOutcome ScreenDomain::cmdCreateStream(
    DeviceRef caller, std::string_view callerDeviceId, std::string_view callerDeviceName,
    DeviceRole callerRole, const CreateStreamRequest& req, uint32_t freshStreamId, uint64_t nowUs) {
    DomainCreateStreamOutcome out;
    if (freshStreamId == 0U) {
        out.error = DomainError::InvalidRequest;
        return out;
    }
    if (req.takeOver && callerRole != DeviceRole::Admin) {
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
    if (req.app && (*req.app >= MAX_APPS || !apps_[*req.app].installed)) {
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
        if (req.displayMode == DisplayRequestMode::CreateVirtual) {
            const SeparateScreenReason reason =
                caps_.separateScreenReason(activeVirtualDisplayCount());
            if (reason == SeparateScreenReason::DriverOutdated) {
                out.error = DomainError::VirtualDisplayDriverOutdated;
                out.installedVersion = caps_.virtualDisplayDriver.version;
                out.bundledVersion = caps_.virtualDisplayDriver.bundledVersion;
                out.fallbackAttachDisplayId = primaryPhysicalDisplayId();
                return out;
            }
            if (reason == SeparateScreenReason::LimitReached ||
                displays_.size() >= MAX_DISPLAY_SOURCES) {
                out.error = DomainError::VirtualDisplayLimitReached;
                out.maxVirtualDisplays = caps_.maxVirtualDisplays;
                out.fallbackAttachDisplayId = primaryPhysicalDisplayId();
                return out;
            }
            if (reason != SeparateScreenReason::None) {
                out.error = DomainError::VirtualDisplayDriverUnavailable;
                out.fallbackAttachDisplayId = primaryPhysicalDisplayId();
                return out;
            }
            chosenSourceId = allocateOpaqueVirtualDisplayId();
            chosenKind = DisplaySourceKind::Virtual;
            needsVirtualCreate = true;
        } else if (req.displayMode == DisplayRequestMode::Attach && !req.targetDisplayId.empty()) {
            const DisplaySourceState* disp = findDisplay(req.targetDisplayId);
            if (disp == nullptr) {
                out.error = DomainError::UnknownDisplay;
                return out;
            }
            chosenSourceId = disp->sourceId;
            chosenKind = disp->kind;
        } else {
            if (!req.targetDisplayId.empty()) {
                if (const DisplaySourceState* disp = findDisplay(req.targetDisplayId)) {
                    chosenSourceId = disp->sourceId;
                    chosenKind = disp->kind;
                }
            }
            if (chosenSourceId.empty()) {
                chosenSourceId = primaryPhysicalDisplayId();
                if (const DisplaySourceState* disp = findDisplay(chosenSourceId)) {
                    chosenKind = disp->kind;
                } else {
                    chosenSourceId = "primary";
                    chosenKind = DisplaySourceKind::Physical;
                }
            }
        }
    }

    // 2. Resolve StreamParams against the SPECIFIC display's HostScreen envelope (MS-SAT-3C).
    const QuickSettings normalizedQs = mergeQuickSettings(QuickSettings{}, req.quickSettings);
    StreamParams pickedParams{};
    ViewerDescriptor effViewer{};
    if (req.viewer.has_value()) {
        const bool isVirt = chosenKind == DisplaySourceKind::Virtual;
        const HostScreen env = envelopeForDisplay(chosenSourceId, isVirt);
        if (wantsAudio && caps_.hostSoundAvailable) soundFailed_ = false;
        const std::optional<StreamParams> chosen = resolveParams(
            env, *req.viewer, normalizedQs, wantsVideo, wantsAudio, isVirt, &effViewer);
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
            if (streams_[i].ownerDevice != caller &&
                streams_[i].transport == StreamTransport::NativeUdp) {
                const uint32_t evictedId = streams_[i].streamId;
                bool relVirt = false;
                uint64_t relLease = 0ULL;
                eraseStreamInternal(i, EndReason::TakenOver, /*recordForOwner=*/true, out.effects,
                                    &relVirt, &relLease);
                out.evictedStreams.push_back(evictedId);
                if (relVirt && relLease != 0ULL) out.releasedVirtualLeases.push_back(relLease);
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
        ensureDisplayAttached(chosenSourceId, chosenKind, w, h, hz,
                              chosenKind == DisplaySourceKind::Virtual ? req.virtualHdr10 : false);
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

    // 5. Compute least-privilege input policy.
    StreamInputPolicy policy = defaultInputPolicyFor(callerRole);
    if (req.requestedInputMode.has_value()) {
        if (callerRole == DeviceRole::Admin ||
            inputModeRankAtMost(*req.requestedInputMode, policy.mode)) {
            policy = StreamInputPolicy::fromMode(*req.requestedInputMode);
        }
    }
    if (req.transport == StreamTransport::CastWebRtc) {
        policy = StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
    }

    // 6. Insert unified ViewerStream entry + internal metadata.
    StreamEntry entry;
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
        req.app ? req.app : (currentApp_ ? currentApp_ : std::optional<AppRef>(DESKTOP_APP));
    entry.params = pickedParams;
    if (req.viewer) entry.baseViewer = *req.viewer;
    entry.quickSettings = normalizedQs;
    if (pickedParams.video) {
        entry.encodeKey = makeProfileKey(entry.displayKey, *pickedParams.video, normalizedQs);
    }
    entry.createdAtUs = nowUs;

    InternalStreamMeta m;
    m.streamId = freshStreamId;
    m.effectiveViewer = effViewer;
    m.shape = pickedParams.video;
    if (req.viewer) m.viewerSalt = req.viewer->salt;
    m.legacyManaged = false;

    streams_.push_back(entry);
    meta_.push_back(std::move(m));
    clearEndedForDevice(caller);

    if (req.transport == StreamTransport::NativeUdp) {
        DomainEffect openEff;
        openEff.kind = DomainEffectKind::OpenNativeLane;
        openEff.streamId = freshStreamId;
        openEff.device = caller;
        openEff.params = entry.params;
        openEff.quickSettings = entry.quickSettings;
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
        if (const DisplaySourceState* d = findDisplay(chosenSourceId)) {
            castEff.viewerCount = std::max<uint32_t>(d->attachCount, 1U);
        }
        out.effects.push_back(std::move(castEff));
    }

    if (req.app) {
        makeCurrentApp(*req.app, nowUs, out.effects);
    } else if (!currentApp_) {
        currentApp_ = DESKTOP_APP;
    }

    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    out.effects.push_back(syncPol);

    syncLegacyPlacesFromStreams();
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
    StreamEntry* const it = findStreamMut(streamId);
    if (it == nullptr) {
        out.error = DomainError::UnknownStream;
        return out;
    }
    if (caller != 0U && it->ownerDevice != caller && callerRole != DeviceRole::Admin) {
        out.error = DomainError::Forbidden;
        return out;
    }

    // Step 1: Compute & validate candidate state BEFORE mutating `it` or `displays_`
    // so 422 NothingPlayable / 404 UnknownDisplay leaves state 100% atomic (B-6).
    const StreamParams prevParams = it->params;
    const bool prevHasAudio = it->hasAudio;
    const AudioRouteMode prevAudioRoute = it->audioRoute;
    const AudioSourceKind prevAudioSource = it->audioSource;
    const uint32_t prevAudioTargetPid = it->audioTargetPid;
    const SoundStrategy prevSoundStrategy = it->soundStrategy;
    const std::string prevDispId = it->displaySourceId;
    const bool prevIsVirt = (it->displayKind == DisplaySourceKind::Virtual) ||
                            useVirtualEnvelopeFor(it->quickSettings.displayStrategy);

    const AudioRouteMode nextAudioRoute = patch.audioRoute.value_or(it->audioRoute);
    const bool audioRouteChanged = nextAudioRoute != prevAudioRoute;
    const bool wantAud = it->transport == StreamTransport::CastWebRtc
                             ? castAudioEnabledForRoute(nextAudioRoute)
                             : wantsAudioFromRoute(nextAudioRoute);
    const bool effectiveSoundPlays =
        caps_.hostSoundAvailable && (!soundFailed_ || (audioRouteChanged && wantAud));
    const bool nextHasAudio = wantAud && effectiveSoundPlays;

    const AudioSourceKind nextAudioSource = patch.audioSource.value_or(it->audioSource);
    const uint32_t nextAudioTargetPid = patch.audioTargetPid.value_or(it->audioTargetPid);
    const SoundStrategy nextSoundStrategy = patch.soundStrategy.value_or(it->soundStrategy);
    const bool audioConfigChanged = (nextAudioSource != prevAudioSource) ||
                                    (nextAudioTargetPid != prevAudioTargetPid) ||
                                    (nextSoundStrategy != prevSoundStrategy);

    bool nextHasVideo = it->hasVideo;
    std::string nextDispId = it->displaySourceId;
    uint32_t nextDispKey = it->displayKey;
    DisplaySourceKind nextDispKind = it->displayKind;
    bool displayChanged = false;
    if (patch.displayMode.has_value() && *patch.displayMode == DisplayRequestMode::None &&
        it->hasVideo) {
        nextHasVideo = false;
        nextDispId.clear();
        nextDispKey = 0U;
        displayChanged = true;
    } else if (patch.targetDisplayId.has_value() && !patch.targetDisplayId->empty() &&
               *patch.targetDisplayId != it->displaySourceId) {
        const DisplaySourceState* targetDisp = findDisplay(*patch.targetDisplayId);
        if (targetDisp == nullptr) {
            out.error = DomainError::UnknownDisplay;
            return out;
        }
        nextHasVideo = true;
        nextDispId = targetDisp->sourceId;
        nextDispKey = targetDisp->displayKey;
        nextDispKind = targetDisp->kind;
        displayChanged = true;
    }

    const QuickSettings nextQs = patch.quickSettings.has_value()
                                     ? mergeQuickSettings(it->quickSettings, *patch.quickSettings)
                                     : it->quickSettings;
    const bool rateTuningChanged =
        patch.quickSettings.has_value() && (patch.quickSettings->maxBitrateKbps.has_value() ||
                                            patch.quickSettings->pacingMode.has_value());

    std::optional<StreamParams> recomputed;
    ViewerDescriptor effViewer{};
    const bool nextIsVirt = (nextDispKind == DisplaySourceKind::Virtual) ||
                            useVirtualEnvelopeFor(nextQs.displayStrategy);
    if (it->transport == StreamTransport::NativeUdp && it->baseViewer.port != 0U) {
        if (!nextHasVideo && !nextHasAudio) {
            out.error = DomainError::NothingPlayable;
            return out;
        }
        const HostScreen env = envelopeForDisplay(nextDispId, nextIsVirt);
        recomputed = resolveParams(env, it->baseViewer, nextQs, nextHasVideo, nextHasAudio,
                                   nextIsVirt, &effViewer);
        if (!recomputed || (nextHasVideo && !recomputed->video) ||
            (!nextHasVideo && nextHasAudio && recomputed->audioChannels == 0U)) {
            out.error = DomainError::NothingPlayable;
            return out;
        }
    }

    // Step 2: Validation succeeded — commit mutations atomically.
    if (audioRouteChanged && wantAud && caps_.hostSoundAvailable) { soundFailed_ = false; }

    uint8_t fastPath = 1U;
    bool structuralChange = audioRouteChanged || audioConfigChanged || displayChanged;
    if (audioConfigChanged || displayChanged) { fastPath = 2U; }

    if (displayChanged) {
        if (nextHasVideo && !nextDispId.empty()) {
            if (DisplaySourceState* nd = findDisplayMut(nextDispId)) { ++nd->attachCount; }
        }
        if (!prevDispId.empty()) {
            detachDisplayAndMaybeGc(prevDispId, out.effects, &out.releaseDetachedVirtualDisplay,
                                    &out.releasedVirtualLeaseId);
            if (it->transport != StreamTransport::CastWebRtc) {
                emitCastViewerCountNoticeIfNeeded(prevDispId, /*joined=*/false, out.effects);
            }
        }
        if (nextHasVideo && !nextDispId.empty() && it->transport != StreamTransport::CastWebRtc) {
            emitCastViewerCountNoticeIfNeeded(nextDispId, /*joined=*/true, out.effects);
        }
        out.displayChanged = true;
        out.detachedDisplayId = prevDispId;
    }

    it->audioRoute = nextAudioRoute;
    it->hasAudio = nextHasAudio;
    it->audioSource = nextAudioSource;
    it->audioTargetPid = nextAudioTargetPid;
    it->soundStrategy = nextSoundStrategy;
    it->hasVideo = nextHasVideo;
    it->displaySourceId = nextDispId;
    it->displayKey = nextDispKey;
    it->displayKind = nextDispKind;
    it->quickSettings = nextQs;
    if (!nextHasVideo) { it->params.video.reset(); }

    if (recomputed.has_value()) {
        const bool codecOrChromaChanged = recomputed->video && prevParams.video &&
                                          (recomputed->video->codec != prevParams.video->codec ||
                                           recomputed->video->chroma != prevParams.video->chroma);
        const bool audioChChanged =
            nextHasAudio && prevHasAudio && recomputed->audioChannels != prevParams.audioChannels;
        const bool needsReplace = (codecOrChromaChanged && !it->baseViewer.liveCodecSwitch) ||
                                  (audioChChanged && !it->baseViewer.liveAudioSwitch);

        InternalStreamMeta* m = findMetaMut(it->streamId);
        if (needsReplace && freshStreamId != 0U) {
            const uint32_t oldId = it->streamId;
            it->streamId = freshStreamId;
            it->params = *recomputed;
            if (recomputed->audioChannels > 0U) { it->audioChannels = recomputed->audioChannels; }
            if (recomputed->video) {
                it->encodeKey =
                    makeProfileKey(it->displayKey, *recomputed->video, it->quickSettings);
            }
            if (m != nullptr) {
                m->streamId = freshStreamId;
                m->effectiveViewer = effViewer;
                m->shape = recomputed->video;
            }
            DomainEffect endEff;
            endEff.kind = DomainEffectKind::CloseNativeLane;
            endEff.streamId = oldId;
            endEff.device = it->ownerDevice;
            endEff.reason = EndReason::Restarted;
            out.effects.push_back(endEff);

            DomainEffect openEff;
            openEff.kind = DomainEffectKind::ReplaceNativeLane;
            openEff.streamId = freshStreamId;
            openEff.replacesStreamId = oldId;
            openEff.device = it->ownerDevice;
            openEff.params = it->params;
            openEff.quickSettings = it->quickSettings;
            openEff.viewerSalt = m != nullptr ? m->viewerSalt : it->baseViewer.salt;
            out.effects.push_back(openEff);

            fastPath = 3U;
            out.replacedStreamId = oldId;
            structuralChange = true;
        } else {
            it->params = *recomputed;
            if (recomputed->audioChannels > 0U) { it->audioChannels = recomputed->audioChannels; }
            if (recomputed->video) {
                it->encodeKey =
                    makeProfileKey(it->displayKey, *recomputed->video, it->quickSettings);
            }
            if (m != nullptr) {
                m->effectiveViewer = effViewer;
                m->shape = recomputed->video;
            }
            const bool videoShapeChanged =
                (it->params.video != prevParams.video) || (nextIsVirt != prevIsVirt);
            if (videoShapeChanged || out.displayChanged) {
                DomainEffect picEff;
                picEff.kind = DomainEffectKind::UpdateNativeLanePicture;
                picEff.streamId = it->streamId;
                picEff.device = it->ownerDevice;
                picEff.params = it->params;
                picEff.quickSettings = it->quickSettings;
                out.effects.push_back(picEff);
                fastPath = std::max<uint8_t>(fastPath, 2U);
                structuralChange = true;
            }
            if (it->params.audioChannels != prevParams.audioChannels ||
                it->hasAudio != prevHasAudio) {
                DomainEffect sndEff;
                sndEff.kind = DomainEffectKind::UpdateNativeLaneSound;
                sndEff.streamId = it->streamId;
                sndEff.device = it->ownerDevice;
                sndEff.sound = it->hasAudio && it->params.audioChannels > 0U;
                sndEff.params = it->params;
                out.effects.push_back(sndEff);
                if (audioChChanged) { fastPath = std::max<uint8_t>(fastPath, 2U); }
                structuralChange = true;
            }
            if (rateTuningChanged) {
                DomainEffect tuneEff;
                tuneEff.kind = DomainEffectKind::UpdateNativeLaneRateTuning;
                tuneEff.streamId = it->streamId;
                tuneEff.device = it->ownerDevice;
                tuneEff.quickSettings = it->quickSettings;
                out.effects.push_back(tuneEff);
            }
        }
    } else if (it->transport == StreamTransport::CastWebRtc) {
        if (audioRouteChanged) {
            const bool wasCastSound = castAudioEnabledForRoute(prevAudioRoute);
            const bool nowCastSound = castAudioEnabledForRoute(it->audioRoute) && soundPlays();
            if (wasCastSound != nowCastSound) {
                DomainEffect castSnd;
                castSnd.kind = DomainEffectKind::SetCastSound;
                castSnd.streamId = it->streamId;
                castSnd.cast = it->castRef;
                castSnd.sound = nowCastSound;
                out.effects.push_back(castSnd);
            }
        }
        if (rateTuningChanged) {
            DomainEffect castTune;
            castTune.kind = DomainEffectKind::UpdateCastRateTuning;
            castTune.streamId = it->streamId;
            castTune.cast = it->castRef;
            castTune.quickSettings = it->quickSettings;
            out.effects.push_back(castTune);
        }
    }

    if (structuralChange) {
        syncLegacyPlacesFromStreams();
        bumpEpochAndStampEnded();
    }
    out.error = DomainError::None;
    out.fastPath = fastPath;
    out.streamId = it->streamId;
    return out;
}

DomainDeleteStreamOutcome ScreenDomain::cmdDeleteStream(DeviceRef caller, DeviceRole callerRole,
                                                        uint32_t streamId, bool stopApp,
                                                        uint64_t nowUs) {
    DomainDeleteStreamOutcome out;
    size_t foundIdx = streams_.size();
    for (size_t i = 0U; i < streams_.size(); ++i) {
        if (streams_[i].streamId == streamId) {
            foundIdx = i;
            break;
        }
    }
    if (foundIdx == streams_.size()) {
        out.error = DomainError::UnknownStream;
        return out;
    }
    const StreamEntry& target = streams_[foundIdx];
    if (caller != 0U && target.ownerDevice != caller && callerRole != DeviceRole::Admin) {
        out.error = DomainError::Forbidden;
        return out;
    }

    out.existed = true;
    out.transport = target.transport;
    out.detachedDisplayId = target.displaySourceId;

    // ERR-WIRE-13: Admin stopping another device's stream (remote Admin or loopback PC
    // Dashboard with caller == 0) emits EndReason::AdminStopped (14).
    const bool adminStoppingPeer =
        (callerRole == DeviceRole::Admin && target.ownerDevice != caller);
    const EndReason reason = adminStoppingPeer ? EndReason::AdminStopped : EndReason::Stopped;
    const bool recordForOwner = (caller != target.ownerDevice);

    eraseStreamInternal(foundIdx, reason, recordForOwner, out.effects, &out.releaseVirtualDisplay,
                        &out.releasedVirtualLeaseId);

    if (stopApp && currentApp_ && *currentApp_ != DESKTOP_APP) {
        const DomainCloseAppOutcome closed =
            cmdCloseApp(caller, callerRole, currentApp_, nowUs, /*force=*/false);
        for (const DomainEffect& eff : closed.effects) out.effects.push_back(eff);
    }

    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    out.effects.push_back(syncPol);

    syncLegacyPlacesFromStreams();
    bumpEpochAndStampEnded();
    out.error = DomainError::None;
    return out;
}

// ---- Legacy v6/v7 POST /api/screen (100% single-picture parity in unified model) ----

DomainLegacyPutOutcome ScreenDomain::cmdLegacyPut(DeviceRef caller, std::string_view callerDeviceId,
                                                  std::string_view callerDeviceName,
                                                  DeviceRole callerRole, const ScreenPut& write,
                                                  uint32_t freshStreamId, uint64_t nowUs,
                                                  uint32_t freshCastStreamId) {
    DomainLegacyPutOutcome out;
    StreamEntry* own = nullptr;
    InternalStreamMeta* ownMeta = nullptr;
    for (StreamEntry& s : streams_) {
        if (s.transport == StreamTransport::NativeUdp && s.ownerDevice == caller) {
            own = &s;
            ownMeta = findMetaMut(s.streamId);
            break;
        }
    }

    const bool asksForSelf = write.video == PictureTarget::Self || write.audio == SoundTarget::Self;
    if (asksForSelf && !write.viewer && (own == nullptr || own->streamId != write.keep)) {
        out.result = PutResult::ViewerNeeded;
        return out;
    }
    if (write.app && (*write.app >= MAX_APPS || !apps_[*write.app].installed)) {
        out.result = PutResult::UnknownApp;
        return out;
    }
    if (write.video == PictureTarget::Cast && write.cast == 0U) {
        out.result = PutResult::UnknownTarget;
        return out;
    }
    if (!write.app && !currentApp_) return out;

    Place nextPicture = legacyPicture_;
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
                                             : routeWithPictureAt(legacyRoute_, nextPicture);
    const Place rawNextSound = soundPlace(nextRoute, nextPicture);

    const bool failedBefore = soundFailed_;
    const bool bringsPicture =
        nextPicture.kind != Place::Kind::None && nextPicture != legacyPicture_;
    const bool asks = write.audio ? *write.audio != SoundTarget::None
                                  : bringsPicture && nextRoute.kind == SoundRouteKind::Picture;
    if (asks && caps_.hostSoundAvailable) soundFailed_ = false;

    const bool callerPicture = nextPicture.isDevice(caller);
    const bool callerSound = rawNextSound.isDevice(caller);

    // Choose envelope for legacy primary picture respecting owner policy & client preference.
    std::optional<DisplayStrategyPreference> effectiveDisplayPref;
    if (write.quickSettings && write.quickSettings->displayStrategy) {
        effectiveDisplayPref = write.quickSettings->displayStrategy;
    } else if (!write.viewer && own != nullptr) {
        effectiveDisplayPref = own->quickSettings.displayStrategy;
    }
    const bool preferVirt = (own != nullptr && own->displayKind == DisplaySourceKind::Virtual) ||
                            useVirtualEnvelopeFor(effectiveDisplayPref);
    const std::string primaryId = primaryPhysicalDisplayId();
    const std::string legacyDisplayId =
        (own != nullptr && !own->displaySourceId.empty())
            ? own->displaySourceId
            : (primaryId.empty() ? std::string("primary") : primaryId);
    const HostScreen env = envelopeForDisplay(legacyDisplayId, preferVirt);

    // Check whether caller can keep/update its existing stream in place or needs replacement.
    const bool matchesOwnId = own != nullptr && ownMeta != nullptr &&
                              (!write.viewer || (own->streamId == write.keep &&
                                                 write.viewer->port == own->baseViewer.port &&
                                                 write.viewer->salt == own->baseViewer.salt));
    const bool canKeepWithoutQs =
        matchesOwnId && (!callerPicture || own->params.video.has_value() || [&] {
            const auto gains = pickVideo(ownMeta->effectiveViewer, env);
            return gains.has_value() && (!ownMeta->shape || *ownMeta->shape == *gains);
        }());

    bool needNewStream = false;
    bool liveUpdate = false;
    StreamParams plannedParams{};
    ViewerDescriptor plannedBaseViewer{};
    ViewerDescriptor plannedEffViewer{};
    QuickSettings plannedQs{};

    if ((callerPicture || callerSound) && matchesOwnId && write.quickSettings &&
        (write.keep == own->streamId ||
         (write.keep == 0U && !write.viewer && !write.video && !write.audio && !write.app))) {
        plannedBaseViewer = own->baseViewer;
        plannedQs = mergeQuickSettings(own->quickSettings, *write.quickSettings);
        const auto resolved = resolveParams(env, plannedBaseViewer, plannedQs, callerPicture,
                                            callerSound, preferVirt, &plannedEffViewer);
        if (!resolved || (callerPicture && !resolved->video) ||
            (!callerPicture && callerSound && resolved->audioChannels == 0U)) {
            soundFailed_ = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
        plannedParams = *resolved;
        const bool codecOrChromaChanged =
            callerPicture && own->params.video &&
            (plannedParams.video->codec != own->params.video->codec ||
             plannedParams.video->chroma != own->params.video->chroma);
        const bool audioChChanged = callerSound && own->hasAudio &&
                                    plannedParams.audioChannels != own->params.audioChannels;
        const bool shapeDiffersOnGain = callerPicture && !own->params.video && ownMeta->shape &&
                                        *ownMeta->shape != *plannedParams.video;
        if ((codecOrChromaChanged && !plannedBaseViewer.liveCodecSwitch) ||
            (audioChChanged && !plannedBaseViewer.liveAudioSwitch) || shapeDiffersOnGain) {
            needNewStream = true;
        } else {
            liveUpdate = true;
        }
    } else if ((callerPicture || callerSound) && !canKeepWithoutQs) {
        if (!write.viewer && own == nullptr) {
            soundFailed_ = failedBefore;
            out.result = PutResult::ViewerNeeded;
            return out;
        }
        plannedBaseViewer = write.viewer ? *write.viewer : own->baseViewer;
        if (plannedBaseViewer.port == 0U) {
            soundFailed_ = failedBefore;
            out.result = PutResult::ViewerNeeded;
            return out;
        }
        const QuickSettings baseQs = write.viewer ? QuickSettings{} : own->quickSettings;
        plannedQs = write.quickSettings ? mergeQuickSettings(baseQs, *write.quickSettings) : baseQs;
        const auto resolved = resolveParams(env, plannedBaseViewer, plannedQs, callerPicture,
                                            callerSound, preferVirt, &plannedEffViewer);
        if (!resolved || (callerPicture && !resolved->video) ||
            (!callerPicture && callerSound && resolved->audioChannels == 0U)) {
            soundFailed_ = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
        plannedParams = *resolved;
        needNewStream = true;
    } else if (callerSound && !callerPicture && own != nullptr && ownMeta != nullptr) {
        if (resolvedAudioChannels(ownMeta->effectiveViewer) == 0U) {
            soundFailed_ = failedBefore;
            out.result = PutResult::NothingPlayable;
            return out;
        }
    }

    // Determine effective sound place (only if target plays sound).
    Place nextSound{};
    if (soundPlays() && rawNextSound.kind != Place::Kind::None) {
        if (rawNextSound.kind == Place::Kind::Cast) {
            nextSound = rawNextSound;
        } else if (rawNextSound.ref == caller && (needNewStream || liveUpdate)) {
            if (resolvedAudioChannels(plannedEffViewer) > 0U) nextSound = rawNextSound;
        } else {
            for (const StreamEntry& s : streams_) {
                if (s.transport == StreamTransport::NativeUdp &&
                    s.ownerDevice == rawNextSound.ref) {
                    const InternalStreamMeta* m = findMeta(s.streamId);
                    const ViewerDescriptor& v = m != nullptr ? m->effectiveViewer : s.baseViewer;
                    if (resolvedAudioChannels(v) > 0U) nextSound = rawNextSound;
                    break;
                }
            }
        }
    }

    const bool callerViewedBefore = own != nullptr || legacyCastSender_ == caller;

    // 1. Evict legacy-managed native streams that no longer hold picture or sound.
    for (size_t i = streams_.size(); i-- > 0U;) {
        const StreamEntry& s = streams_[i];
        const InternalStreamMeta* m = findMeta(s.streamId);
        if (s.transport != StreamTransport::NativeUdp || m == nullptr || !m->legacyManaged) {
            continue;
        }
        const bool keepsPic = nextPicture.isDevice(s.ownerDevice);
        const bool keepsSnd = nextSound.isDevice(s.ownerDevice);
        if (!keepsPic && !keepsSnd) {
            EndReason reason = EndReason::Stopped;
            if (s.ownerDevice != caller) {
                const Place& targetPlace =
                    legacyPicture_.isDevice(s.ownerDevice) ? nextPicture : nextSound;
                reason = targetPlace.kind != Place::Kind::None ? EndReason::TakenOver
                                                               : EndReason::Stopped;
            }
            eraseStreamInternal(i, reason, /*recordForOwner=*/s.ownerDevice != caller, out.effects);
        }
    }

    // 2. Move Cast (first-class CastWebRtc stream in streams_!).
    const bool castSoundBefore = legacySound_.kind == Place::Kind::Cast;
    const bool castSoundAfter = nextSound.kind == Place::Kind::Cast;
    if (legacyPicture_.kind == Place::Kind::Cast && legacyPicture_ != nextPicture) {
        const EndReason castReason =
            nextPicture.kind == Place::Kind::None ? EndReason::Stopped : EndReason::TakenOver;
        for (size_t i = streams_.size(); i-- > 0U;) {
            if (streams_[i].transport == StreamTransport::CastWebRtc &&
                streams_[i].castRef == legacyPicture_.ref) {
                const bool recOwner = streams_[i].ownerDevice != caller;
                eraseStreamInternal(i, castReason, recOwner, out.effects);
            }
        }
        legacyCastSender_ = 0U;
    }
    if (nextPicture.kind == Place::Kind::Cast) {
        if (legacyPicture_ != nextPicture) {
            const std::string castDisp = primaryId.empty() ? std::string("primary") : primaryId;
            ensureDisplayAttached(castDisp, DisplaySourceKind::Physical,
                                  caps_.physicalEnvelope.width, caps_.physicalEnvelope.height,
                                  caps_.physicalEnvelope.refreshHz, caps_.physicalEnvelope.hdr10);
            // Ensure CastWebRtc and a co-created NativeUdp audio stream never share a streamId.
            uint32_t castStreamId = (freshCastStreamId != 0U && freshCastStreamId != freshStreamId)
                                        ? freshCastStreamId
                                        : freshStreamId;
            if (needNewStream && castStreamId == freshStreamId) {
                castStreamId = freshStreamId ^ 0x4000'0000U;
                while (castStreamId == 0U || castStreamId == freshStreamId ||
                       findStream(castStreamId) != nullptr) {
                    ++castStreamId;
                }
            }
            StreamEntry castEntry;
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

            InternalStreamMeta cm;
            cm.streamId = castStreamId;
            cm.legacyManaged = true;
            streams_.push_back(std::move(castEntry));
            meta_.push_back(std::move(cm));
            legacyCastSender_ = caller;

            DomainEffect sc;
            sc.kind = DomainEffectKind::StartCast;
            sc.streamId = castStreamId;
            sc.cast = nextPicture.ref;
            sc.device = caller;
            sc.sound = castSoundAfter;
            if (const DisplaySourceState* d = findDisplay(castDisp)) {
                sc.viewerCount = std::max<uint32_t>(d->attachCount, 1U);
            }
            out.effects.push_back(sc);
        } else if (castSoundBefore != castSoundAfter) {
            for (StreamEntry& s : streams_) {
                if (s.transport == StreamTransport::CastWebRtc && s.castRef == nextPicture.ref) {
                    s.hasAudio = castSoundAfter;
                    s.audioRoute =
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
        for (size_t i = streams_.size(); i-- > 0U;) {
            if (streams_[i].transport == StreamTransport::NativeUdp &&
                streams_[i].ownerDevice == caller) {
                replacesId = streams_[i].streamId;
                eraseStreamInternal(i, EndReason::Restarted, /*recordForOwner=*/false, out.effects);
            }
        }
        std::string dispId;
        DisplaySourceKind dispKind = DisplaySourceKind::Physical;
        if (callerPicture) {
            dispId = primaryId.empty() ? std::string("primary") : primaryId;
            ensureDisplayAttached(dispId, dispKind, caps_.physicalEnvelope.width,
                                  caps_.physicalEnvelope.height, caps_.physicalEnvelope.refreshHz,
                                  caps_.physicalEnvelope.hdr10);
        }
        StreamEntry entry;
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
        entry.inputPolicy = defaultInputPolicyFor(callerRole);
        entry.prePanicMode = entry.inputPolicy.mode;
        entry.audioRoute =
            callerSound ? (callerPicture ? AudioRouteMode::WithStream : AudioRouteMode::DeviceOnly)
                        : AudioRouteMode::Off;
        entry.audioChannels = plannedParams.audioChannels > 0U ? plannedParams.audioChannels : 2U;
        entry.app = write.app ? write.app : currentApp_;
        entry.params = plannedParams;
        entry.baseViewer = plannedBaseViewer;
        entry.quickSettings = plannedQs;
        if (plannedParams.video) {
            entry.encodeKey = makeProfileKey(entry.displayKey, *plannedParams.video, plannedQs);
        }
        entry.createdAtUs = nowUs;

        InternalStreamMeta m;
        m.streamId = freshStreamId;
        m.effectiveViewer = plannedEffViewer;
        m.shape = plannedParams.video;
        m.viewerSalt = plannedBaseViewer.salt;
        m.legacyManaged = true;

        streams_.push_back(entry);
        meta_.push_back(std::move(m));

        DomainEffect makeEff;
        makeEff.kind = replacesId != 0U ? DomainEffectKind::ReplaceNativeLane
                                        : DomainEffectKind::OpenNativeLane;
        makeEff.streamId = freshStreamId;
        makeEff.replacesStreamId = replacesId;
        makeEff.device = caller;
        makeEff.params = entry.params;
        makeEff.quickSettings = entry.quickSettings;
        makeEff.viewerSalt = plannedBaseViewer.salt;
        out.effects.push_back(std::move(makeEff));
    } else if (liveUpdate) {
        for (StreamEntry& s : streams_) {
            if (s.transport == StreamTransport::NativeUdp && s.ownerDevice == caller) {
                InternalStreamMeta* m = findMetaMut(s.streamId);
                s.quickSettings = plannedQs;
                if (m != nullptr) m->effectiveViewer = plannedEffViewer;
                if (s.params.video && plannedParams.video &&
                    *plannedParams.video != *s.params.video) {
                    s.params.video = plannedParams.video;
                    if (m != nullptr) m->shape = plannedParams.video;
                    s.encodeKey =
                        makeProfileKey(s.displayKey, *plannedParams.video, s.quickSettings);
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
    for (StreamEntry& s : streams_) {
        InternalStreamMeta* m = findMetaMut(s.streamId);
        if (s.transport != StreamTransport::NativeUdp || m == nullptr || !m->legacyManaged) {
            continue;
        }
        const bool wantPic = nextPicture.isDevice(s.ownerDevice);
        const uint8_t wantCh =
            nextSound.isDevice(s.ownerDevice) ? resolvedAudioChannels(m->effectiveViewer) : 0U;

        if (wantPic != s.params.video.has_value()) {
            if (!m->shape) m->shape = pickVideo(m->effectiveViewer, env);
            s.params.video = wantPic ? m->shape : std::nullopt;
            s.hasVideo = wantPic;
            if (wantPic && s.displaySourceId.empty()) {
                s.displaySourceId = primaryId.empty() ? std::string("primary") : primaryId;
                s.displayKey = displayKeyFromId(s.displaySourceId);
                ensureDisplayAttached(s.displaySourceId, DisplaySourceKind::Physical,
                                      caps_.physicalEnvelope.width, caps_.physicalEnvelope.height,
                                      caps_.physicalEnvelope.refreshHz,
                                      caps_.physicalEnvelope.hdr10);
            } else if (!wantPic && !s.displaySourceId.empty()) {
                detachDisplayAndMaybeGc(s.displaySourceId, out.effects);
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
            if (wantCh > 0U) s.audioChannels = wantCh;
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

    legacyPicture_ = nextPicture;
    legacyRoute_ = nextRoute;
    legacySound_ = nextSound;

    const bool callerViewsNow =
        findDevicePrimaryStream(caller) != nullptr || legacyCastSender_ == caller;
    if (callerViewedBefore || callerViewsNow) clearEndedForDevice(caller);
    if (write.app) makeCurrentApp(*write.app, nowUs, out.effects);
    if (legacyPicture_.kind == Place::Kind::None && legacySound_.kind == Place::Kind::None &&
        streams_.empty() && currentApp_ == DESKTOP_APP) {
        currentApp_.reset();
    }

    // Do not bump epoch for pure rate-only Fast Path 1 tweaks that emitted only rate tuning.
    const bool onlyRateTuning =
        write.quickSettings && isRateTuningOnly(*write.quickSettings) && !write.app &&
        !write.video && !write.audio && !needNewStream &&
        std::all_of(out.effects.begin(), out.effects.end(), [](const DomainEffect& e) {
            return e.kind == DomainEffectKind::UpdateNativeLaneRateTuning;
        });
    if (!onlyRateTuning) bumpEpochAndStampEnded();

    out.result = PutResult::Ok;
    out.asksForSound = asks;
    return out;
}

// ---- App Close (MS-SAT-5 Auth), Input Policy, Panic Mute, Cast Admin, External Peer ----

DomainCloseAppOutcome ScreenDomain::cmdCloseApp(DeviceRef caller, DeviceRole callerRole,
                                                std::optional<AppRef> app, uint64_t nowUs,
                                                bool force) {
    DomainCloseAppOutcome out;
    if (!app || *app >= MAX_APPS || !apps_[*app].installed) {
        out.result = DomainCloseResult::UnknownApp;
        return out;
    }
    if (*app == DESKTOP_APP) {
        out.result = DomainCloseResult::NotClosable;
        return out;
    }
    // MS-SAT-5: enforce Admin OR caller owning an active Interactive stream.
    if (caller != 0U && callerRole != DeviceRole::Admin) {
        bool hasInteractive = false;
        for (const StreamEntry& s : streams_) {
            if (s.ownerDevice == caller && s.inputPolicy.mode == InputControlMode::Interactive) {
                hasInteractive = true;
                break;
            }
        }
        if (!hasInteractive) {
            out.result = DomainCloseResult::Forbidden;
            return out;
        }
    }

    if (!force && closing_[*app] && nowUs < closeDeadlinesUs_[*app]) return out;

    if (apps_[*app].running) {
        DomainEffect eff;
        eff.kind = DomainEffectKind::AskAppToClose;
        eff.app = *app;
        eff.force = force;
        out.effects.push_back(eff);
        closing_[*app] = true;
        closeState_[*app] = AppCloseState::Closing;
        closeDeadlinesUs_[*app] = nowUs + closeWaitUs_;
        bumpEpochAndStampEnded();
    } else if (currentApp_ == *app) {
        for (size_t i = streams_.size(); i-- > 0U;) {
            const bool recordOwner = streams_[i].ownerDevice != caller;
            eraseStreamInternal(i, EndReason::Closed, recordOwner, out.effects);
        }
        currentApp_.reset();
        appStarting_ = false;
        DomainEffect cancel;
        cancel.kind = DomainEffectKind::CancelAppStart;
        cancel.app = *app;
        cancel.force = force;
        out.effects.push_back(cancel);
        syncLegacyPlacesFromStreams();
        bumpEpochAndStampEnded();
    }
    return out;
}

DomainError ScreenDomain::cmdSetInputPolicy(DeviceRef caller, DeviceRole callerRole,
                                            uint32_t streamId, InputControlMode requestedMode,
                                            DomainEffects& effects) {
    StreamEntry* const it = findStreamMut(streamId);
    if (it == nullptr) return DomainError::UnknownStream;
    if (callerRole != DeviceRole::Admin) {
        if (it->ownerDevice != caller) return DomainError::Forbidden;
        if (!inputModeRankAtMost(requestedMode, it->inputPolicy.mode)) {
            return DomainError::Forbidden;
        }
    }
    if (panicMutedGuests_ && it->ownerRole == DeviceRole::Guest &&
        requestedMode != InputControlMode::ViewOnly) {
        return DomainError::Forbidden;
    }
    it->inputPolicy = StreamInputPolicy::fromMode(requestedMode);
    it->prePanicMode = requestedMode;
    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    effects.push_back(syncPol);
    bumpEpochAndStampEnded();
    return DomainError::None;
}

DomainError ScreenDomain::cmdSetPanicMute(DeviceRole callerRole, bool muted,
                                          DomainEffects& effects) {
    if (callerRole != DeviceRole::Admin) return DomainError::Forbidden;
    if (panicMutedGuests_ == muted) return DomainError::None;
    panicMutedGuests_ = muted;
    for (StreamEntry& s : streams_) {
        if (s.ownerRole != DeviceRole::Guest) continue;
        if (muted) {
            s.prePanicMode = s.inputPolicy.mode;
            s.inputPolicy = StreamInputPolicy::fromMode(InputControlMode::ViewOnly);
        } else {
            s.inputPolicy = StreamInputPolicy::fromMode(s.prePanicMode);
        }
    }
    DomainEffect syncPol;
    syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
    effects.push_back(syncPol);
    bumpEpochAndStampEnded();
    return DomainError::None;
}

DomainCreateStreamOutcome ScreenDomain::cmdStartCastAdmin(CastRef castRef, bool sound,
                                                          uint32_t freshStreamId, uint64_t nowUs) {
    // If already casting to the same target, toggle sound cleanly without recreating stream.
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

    // If already casting to another target, stop the prior Cast stream cleanly first.
    DomainEffects priorStopEffects;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].transport == StreamTransport::CastWebRtc &&
            streams_[i].castRef != castRef) {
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
    if (streams_.empty() && legacyPicture_.kind == Place::Kind::None &&
        legacySound_.kind == Place::Kind::None) {
        return effects;
    }
    for (size_t i = streams_.size(); i-- > 0U;) {
        eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
    }
    legacyPicture_ = {};
    legacySound_ = {};
    legacyRoute_ = {};
    legacyCastSender_ = 0U;
    if (currentApp_ == DESKTOP_APP) currentApp_.reset();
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
    if (chosenSourceId.empty() || findDisplay(chosenSourceId) == nullptr) {
        chosenSourceId = primaryPhysicalDisplayId();
        if (chosenSourceId.empty()) chosenSourceId = "primary";
    }
    const DisplaySourceKind kind = findDisplay(chosenSourceId) != nullptr
                                       ? findDisplay(chosenSourceId)->kind
                                       : DisplaySourceKind::Physical;
    ensureDisplayAttached(chosenSourceId, kind, video.width, video.height, video.fps, video.hdr10);

    StreamEntry entry;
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
    entry.encodeKey = makeProfileKey(entry.displayKey, video, {});
    entry.createdAtUs = nowUs;

    InternalStreamMeta m;
    m.streamId = streamId;
    m.legacyManaged = false;
    streams_.push_back(std::move(entry));
    meta_.push_back(std::move(m));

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
        if (streams_[i].streamId == streamId) {
            out.existed = true;
            out.transport = streams_[i].transport;
            out.detachedDisplayId = streams_[i].displaySourceId;
            eraseStreamInternal(i, reason, /*recordForOwner=*/false, out.effects,
                                &out.releaseVirtualDisplay, &out.releasedVirtualLeaseId);
            syncLegacyPlacesFromStreams();
            bumpEpochAndStampEnded();
            return out;
        }
    }
    out.error = DomainError::UnknownStream;
    return out;
}

// ---- Platform Events ----

DomainEffects ScreenDomain::onAppsUpdated(const AppPresences& apps, uint32_t revision) {
    DomainEffects effects;
    const bool currentWasClosing =
        currentApp_ && *currentApp_ < MAX_APPS &&
        (closing_[*currentApp_] || closeState_[*currentApp_] != AppCloseState::None);
    const AppPresences beforeApps = apps_;
    const uint32_t beforeRev = appsRevision_;
    const std::optional<AppRef> beforeApp = currentApp_;
    const bool beforeStarting = appStarting_;
    const AppFlags beforeClosing = closing_;
    const AppCloseStates beforeCloseState = closeState_;

    apps_ = apps;
    appsRevision_ = revision;
    apps_[DESKTOP_APP] = {true, true};
    for (AppPresence& a : apps_) a.running = a.running && a.installed;
    for (size_t i = 0U; i < MAX_APPS; ++i) {
        if (!apps_[i].running) {
            closing_[i] = false;
            closeState_[i] = AppCloseState::None;
        }
    }

    if (currentApp_) {
        const AppPresence& cur = apps_[*currentApp_];
        if (cur.running) {
            appStarting_ = false;
            exitGracePending_ = false;
            exitGraceDeadlineUs_ = 0ULL;
        } else if (!appStarting_ || !cur.installed) {
            if (!currentWasClosing && cur.installed && exitGraceUs_ > 0ULL &&
                *currentApp_ != DESKTOP_APP) {
                exitGracePending_ = true;
            } else {
                handleAppExited(0ULL, currentWasClosing, effects);
            }
        }
    } else {
        exitGracePending_ = false;
        exitGraceDeadlineUs_ = 0ULL;
    }

    if (apps_ != beforeApps || appsRevision_ != beforeRev || currentApp_ != beforeApp ||
        appStarting_ != beforeStarting || closing_ != beforeClosing ||
        closeState_ != beforeCloseState || !effects.empty()) {
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onAppStartFailed(AppRef app) {
    DomainEffects effects;
    if (currentApp_ != app || !appStarting_) return effects;
    for (size_t i = streams_.size(); i-- > 0U;) {
        eraseStreamInternal(i, EndReason::LaunchFailed, /*recordForOwner=*/true, effects);
    }
    currentApp_.reset();
    appStarting_ = false;
    syncLegacyPlacesFromStreams();
    bumpEpochAndStampEnded();
    return effects;
}

DomainEffects ScreenDomain::onAppCloseRefused(AppRef app) {
    if (app >= MAX_APPS || app == DESKTOP_APP) return {};
    if (!apps_[app].running || closeState_[app] != AppCloseState::Closing) return {};
    closing_[app] = false;
    closeState_[app] = AppCloseState::StillRunning;
    bumpEpochAndStampEnded();
    return {};
}

void ScreenDomain::onVirtualDisplayAcquired(const std::string& sourceId, uint64_t leaseId,
                                            uint32_t width, uint32_t height, uint32_t refreshHz,
                                            bool hdr10) {
    bool transitioned = false;
    if (DisplaySourceState* disp = findDisplayMut(sourceId)) {
        disp->virtualLeaseId = leaseId;
        if (width > 0U) disp->width = width;
        if (height > 0U) disp->height = height;
        if (refreshHz > 0U) disp->refreshHz = refreshHz;
        disp->hdr10 = hdr10;
    }
    for (StreamEntry& s : streams_) {
        if (s.displaySourceId == sourceId && s.state == StreamLifecycleState::AllocatingDisplay) {
            s.state = StreamLifecycleState::Live;
            transitioned = true;
        }
    }
    if (transitioned) bumpEpochAndStampEnded();
}

DomainEffects ScreenDomain::onVirtualDisplayAcquireFailed(const std::string& sourceId,
                                                          EndReason reason) {
    DomainEffects effects;
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].displaySourceId == sourceId) {
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
        }
    }
    syncLegacyPlacesFromStreams();
    if (!effects.empty()) bumpEpochAndStampEnded();
    return effects;
}

void ScreenDomain::onVirtualDisplayFirstFrame(const std::string& sourceId) noexcept {
    if (DisplaySourceState* disp = findDisplayMut(sourceId)) { disp->deliveredFirstFrame = true; }
}

void ScreenDomain::onPhysicalMonitorsBlankedChanged(bool blanked) noexcept {
    caps_.physicalMonitorsBlanked = blanked;
}

DomainEffects ScreenDomain::onStreamFailed(uint32_t streamId, EndReason reason) {
    DomainEffects effects;
    for (size_t i = 0U; i < streams_.size(); ++i) {
        if (streams_[i].streamId == streamId) {
            const DeviceRef owner = streams_[i].ownerDevice;
            const bool hadAudio = streams_[i].hasAudio;
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
            if (hadAudio && legacyRoute_.kind == SoundRouteKind::Device &&
                legacyRoute_.holder == owner) {
                // Lost dedicated sound receiver stays quiet instead of shifting audio back to TV.
                legacyRoute_ = {SoundRouteKind::None, 0U};
                legacySound_ = {};
            }
            syncLegacyPlacesFromStreams();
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
        if (streams_[i].transport == StreamTransport::CastWebRtc &&
            streams_[i].castRef == castRef) {
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
            removed = true;
        }
    }
    if (!removed && legacyPicture_ != Place{Place::Kind::Cast, castRef}) return effects;
    if (legacyPicture_ == Place{Place::Kind::Cast, castRef}) {
        legacyPicture_ = {};
        if (legacySound_ == Place{Place::Kind::Cast, castRef}) legacySound_ = {};
        legacyCastSender_ = 0U;
    }
    syncLegacyPlacesFromStreams();
    bumpEpochAndStampEnded();
    return effects;
}

DomainEffects ScreenDomain::onHostSoundAvailabilityChanged(bool available, uint8_t maxChannels,
                                                           uint8_t capturedChannels) {
    caps_.hostSoundAvailable = available;
    if (maxChannels > 0U) caps_.hostSoundMaxChannels = maxChannels;
    if (capturedChannels > 0U) caps_.capturedAudioChannels = capturedChannels;
    return available ? DomainEffects{} : onSoundFailed();
}

DomainEffects ScreenDomain::onSoundFailed() {
    DomainEffects effects;
    soundFailed_ = true;
    bool changed = false;
    for (size_t i = streams_.size(); i-- > 0U;) {
        StreamEntry& s = streams_[i];
        if (!s.hasAudio) continue;
        if (!s.hasVideo) {
            // Audio-only stream has nothing left to play.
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
    if (legacySound_.kind != Place::Kind::None) {
        legacySound_ = {};
        changed = true;
    }
    if (changed) {
        syncLegacyPlacesFromStreams();
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onSessionEnded(DeviceRef device, EndReason reason) {
    DomainEffects effects;
    bool changed = false;
    // Per contract: session disconnect ends native streams but leaves Cast playing on the TV!
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].ownerDevice == device &&
            streams_[i].transport != StreamTransport::CastWebRtc) {
            eraseStreamInternal(i, reason, /*recordForOwner=*/true, effects);
            changed = true;
        }
    }
    if (legacyRoute_.kind == SoundRouteKind::Device && legacyRoute_.holder == device) {
        legacyRoute_ = {SoundRouteKind::None, 0U};
        legacySound_ = {};
        changed = true;
    }
    if (changed) {
        DomainEffect syncPol;
        syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
        effects.push_back(syncPol);
        syncLegacyPlacesFromStreams();
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onDeviceRemoved(DeviceRef device) {
    DomainEffects effects;
    bool changed = false;
    // D-93: unpairing/removing a device ends BOTH its native streams (SessionClosed)
    // AND any Cast stream it owns (Stopped)!
    for (size_t i = streams_.size(); i-- > 0U;) {
        if (streams_[i].ownerDevice != device) continue;
        const EndReason r = streams_[i].transport == StreamTransport::CastWebRtc
                                ? EndReason::Stopped
                                : EndReason::SessionClosed;
        eraseStreamInternal(i, r, /*recordForOwner=*/true, effects);
        changed = true;
    }
    if (legacyRoute_.kind == SoundRouteKind::Device && legacyRoute_.holder == device) {
        legacyRoute_ = {SoundRouteKind::None, 0U};
        legacySound_ = {};
        changed = true;
    }
    if (changed) {
        DomainEffect syncPol;
        syncPol.kind = DomainEffectKind::SyncSessionInputPolicies;
        effects.push_back(syncPol);
        syncLegacyPlacesFromStreams();
        bumpEpochAndStampEnded();
    }
    return effects;
}

DomainEffects ScreenDomain::onTick(uint64_t nowUs) {
    DomainEffects effects;
    bool changed = false;
    if (appStarting_ && nowUs >= startDeadlineUs_) {
        currentApp_ = DESKTOP_APP;
        appStarting_ = false;
        changed = true;
    }
    if (exitGracePending_) {
        if (!currentApp_ || apps_[*currentApp_].running) {
            exitGracePending_ = false;
            exitGraceDeadlineUs_ = 0ULL;
        } else if (exitGraceDeadlineUs_ == 0ULL) {
            exitGraceDeadlineUs_ = nowUs + exitGraceUs_;
        } else if (nowUs >= exitGraceDeadlineUs_) {
            handleAppExited(nowUs, /*userClosed=*/false, effects);
            changed = true;
        }
    }
    for (size_t i = 0U; i < MAX_APPS; ++i) {
        if (closing_[i] && nowUs >= closeDeadlinesUs_[i]) {
            closing_[i] = false;
            closeState_[i] = apps_[i].running ? AppCloseState::StillRunning : AppCloseState::None;
            changed = true;
        }
    }
    for (EndedEntry& e : endedEntries_) {
        if (e.device != 0U && e.lapsesAtUs == 0ULL) e.lapsesAtUs = nowUs + ENDED_FOR_US;
    }
    const size_t beforeEnded = endedEntries_.size();
    std::erase_if(endedEntries_, [nowUs](const EndedEntry& e) {
        return e.lapsesAtUs > 0ULL && nowUs >= e.lapsesAtUs;
    });
    if (endedEntries_.size() != beforeEnded) changed = true;

    if (changed || !effects.empty()) bumpEpochAndStampEnded();
    return effects;
}

std::optional<uint64_t> ScreenDomain::nextDueUs() const noexcept {
    std::optional<uint64_t> due;
    const auto by = [&due](uint64_t atUs) { due = due ? std::min(*due, atUs) : atUs; };
    if (appStarting_) by(startDeadlineUs_);
    if (exitGracePending_) by(exitGraceDeadlineUs_);
    for (size_t i = 0U; i < MAX_APPS; ++i) {
        if (closing_[i]) by(closeDeadlinesUs_[i]);
    }
    for (const EndedEntry& e : endedEntries_) {
        if (e.device != 0U) by(e.lapsesAtUs);
    }
    return due;
}

void ScreenDomain::forgetDevice(DeviceRef device) {
    const size_t before = endedEntries_.size();
    clearEndedForDevice(device);
    if (endedEntries_.size() != before) bumpEpochAndStampEnded();
}

// ---- Queries & Declarative ConvergencePlan ----

uint32_t ScreenDomain::activeVirtualDisplayCount() const noexcept {
    uint32_t count = 0U;
    for (const DisplaySourceState& d : displays_) {
        if (d.kind == DisplaySourceKind::Virtual &&
            (d.attachCount > 0U || d.virtualLeaseId != 0ULL)) {
            ++count;
        }
    }
    return count;
}

uint32_t ScreenDomain::activeCastStreamCount() const noexcept {
    uint32_t count = 0U;
    for (const StreamEntry& s : streams_) {
        if (s.transport == StreamTransport::CastWebRtc) ++count;
    }
    return count;
}

bool ScreenDomain::shouldBlankPhysicalMonitors() const noexcept {
    bool anyVideo = false;
    bool anyVirtualDelivered = false;
    for (const StreamEntry& s : streams_) {
        if (!s.hasVideo) continue;
        anyVideo = true;
        if (s.displayKind == DisplaySourceKind::Physical) return false;
        if (const DisplaySourceState* disp = findDisplay(s.displaySourceId)) {
            if (disp->kind == DisplaySourceKind::Virtual && disp->deliveredFirstFrame) {
                anyVirtualDelivered = true;
            }
        }
    }
    return anyVideo && anyVirtualDelivered;
}

bool ScreenDomain::shouldMuteHostSpeakers() const noexcept {
    bool anyAudio = false;
    for (const StreamEntry& s : streams_) {
        if (s.audioRoute == AudioRouteMode::PcOnly || s.audioRoute == AudioRouteMode::Both) {
            return false;
        }
        if (s.hasAudio) anyAudio = true;
    }
    return anyAudio;
}

bool ScreenDomain::hasAnyActiveAudioStream() const noexcept {
    return std::any_of(streams_.begin(), streams_.end(),
                       [](const StreamEntry& s) { return s.hasAudio; });
}

uint8_t ScreenDomain::requiredCaptureChannels() const noexcept {
    uint8_t maxCh = 0U;
    for (const StreamEntry& s : streams_) {
        if (!s.hasAudio) continue;
        const uint8_t ch = s.params.audioChannels > 0U ? s.params.audioChannels : s.audioChannels;
        maxCh = std::max(maxCh, ch > 0U ? ch : uint8_t{2U});
    }
    if (maxCh == 0U) return 0U;
    if (caps_.hostSoundMaxChannels > 0U) maxCh = std::min(maxCh, caps_.hostSoundMaxChannels);
    if (maxCh >= 8U) return 8U;
    if (maxCh >= 6U) return 6U;
    return 2U;
}

bool ScreenDomain::canResetDisplayMode(std::string_view sourceId) const noexcept {
    const DisplaySourceState* disp = findDisplay(sourceId);
    return disp == nullptr || disp->attachCount == 0U;
}

bool ScreenDomain::namesApp(AppRef app) const noexcept {
    if (currentApp_ == app) return true;
    if (app < MAX_APPS && (closing_[app] || closeState_[app] != AppCloseState::None)) return true;
    return std::any_of(endedEntries_.begin(), endedEntries_.end(),
                       [app](const EndedEntry& e) { return e.device != 0U && e.app == app; });
}

ScreenPlaces ScreenDomain::legacyPlaces() const noexcept {
    return {legacyPicture_, legacySound_, legacyCastSender_};
}

std::optional<ScreenView::Ended> ScreenDomain::latestEndedFor(DeviceRef caller) const noexcept {
    if (caller == 0U) return std::nullopt;
    for (const EndedEntry& e : endedEntries_) {
        if (e.device == caller) return ScreenView::Ended{e.reason, e.what, e.app, e.epoch};
    }
    return std::nullopt;
}

std::optional<QuickSettings> ScreenDomain::streamQuickSettings(uint32_t streamId) const noexcept {
    if (const StreamEntry* s = findStream(streamId)) return s->quickSettings;
    return std::nullopt;
}

uint32_t ScreenDomain::activeStreamOf(DeviceRef device) const noexcept {
    if (const StreamEntry* s = findDevicePrimaryStream(device)) return s->streamId;
    return 0U;
}

ConvergencePlan ScreenDomain::convergencePlan() const {
    ConvergencePlan plan;
    plan.videoStreams.reserve(streams_.size());
    plan.audioStreams.reserve(streams_.size());

    for (const StreamEntry& s : streams_) {
        if (s.hasVideo) {
            ConvergencePlan::WantedVideo v{};
            v.streamId = s.streamId;
            v.transport = s.transport;
            v.displaySourceId = s.displaySourceId;
            v.displayKind = s.displayKind;
            if (const DisplaySourceState* disp = findDisplay(s.displaySourceId)) {
                v.virtualLeaseId = disp->virtualLeaseId;
            }
            if (s.params.video) v.video = *s.params.video;
            v.baseViewer = s.baseViewer;
            v.quickSettings = s.quickSettings;
            v.encodeKey = s.encodeKey;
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

    plan.requiredCaptureChannels = requiredCaptureChannels();
    plan.muteHostSpeakers = shouldMuteHostSpeakers();
    plan.shouldBlankPhysicalMonitors = shouldBlankPhysicalMonitors();
    plan.hasAnyActiveMedia = !streams_.empty();
    plan.keepHostAwake = !streams_.empty();
    return plan;
}

} // namespace satellite::screen
