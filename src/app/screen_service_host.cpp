// SPDX-License-Identifier: LGPL-3.0-or-later
// ScreenService worker helpers, domain effect dispatcher, and narrow ISupervisorHost
// implementations (0 friend classes, 0 new locks).
#include "app/screen_service.h"

#include "core/screen/vdisplay_mode_policy.h"
#include "core/session_service.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace satellite::screen {

DeviceRef ScreenService::refOfLocked(const std::string& deviceId) {
    Device& device = devices_[deviceId];
    if (device.ref == 0U) { device.ref = nextDevice_++; }
    return device.ref;
}

const ScreenService::Device* ScreenService::deviceOfLocked(DeviceRef ref) const {
    const auto it = std::find_if(devices_.begin(), devices_.end(),
                                 [ref](const auto& entry) { return entry.second.ref == ref; });
    return it == devices_.end() ? nullptr : &it->second;
}

const std::string* ScreenService::idOfLocked(DeviceRef ref) const {
    const auto it = std::find_if(devices_.begin(), devices_.end(),
                                 [ref](const auto& entry) { return entry.second.ref == ref; });
    return it == devices_.end() ? nullptr : &it->first;
}

ScreenOverview::Spot ScreenService::spotLocked(const Place& place, DeviceRef castSender) const {
    ScreenOverview::Spot out;
    out.on = place.kind;
    if (place.kind == Place::Kind::None) { return out; }
    const bool isCast = place.kind == Place::Kind::Cast;
    if (const std::string* id = idOfLocked(isCast ? castSender : place.ref)) {
        out.deviceId = *id;
        out.name = devices_.at(*id).name;
    }
    if (!isCast) { return out; }
    const auto tv = castKnown_.find(place.ref);
    out.name = tv != castKnown_.end() ? tv->second.name : std::string();
    return out;
}

ScreenPut ScreenService::resolveLocked(const ScreenRequest& request) const {
    ScreenPut write;
    if (request.app) { write.app = catalog_.findLocked(*request.app).value_or(UNLISTED_APP); }
    write.video = request.video;
    for (const auto& [ref, device] : castKnown_) {
        if (device.target == request.castTarget) { write.cast = ref; }
    }
    write.audio = request.audio;
    write.keep = request.keep;
    write.viewer = request.viewer;
    write.quickSettings = request.quickSettings;
    return write;
}

DomainEffects ScreenService::endSessionLocked(const EndedSession& session, SessionEnding how) {
    const auto known = devices_.find(session.deviceId);
    if (known == devices_.end() || known->second.grant > session.grant) { return {}; }
    const DeviceRef ref = known->second.ref;

    switch (how) {
    case SessionEnding::Shutdown:
        return domain_.onSessionEnded(ref, EndReason::Shutdown);
    case SessionEnding::Closed:
    case SessionEnding::TimedOut:
        return domain_.onSessionEnded(ref, EndReason::SessionClosed);
    case SessionEnding::Kicked:
        return domain_.onDeviceRemoved(ref);
    case SessionEnding::Unpaired: {
        const DomainEffects effects = domain_.onDeviceRemoved(ref);
        domain_.forgetDevice(ref);
        crypto_.secureZero(known->second.laneInfo.pairingKey.data(),
                           known->second.laneInfo.pairingKey.size());
        devices_.erase(known);
        return effects;
    }
    }
    return domain_.onSessionEnded(ref, EndReason::SessionClosed);
}

void ScreenService::applyAppEffectLocked(const DomainEffect& effect) {
    Job job;
    job.app = effect.app;
    job.appId = catalog_.entryLocked(effect.app).id;
    job.force = effect.force;
    if (effect.kind == DomainEffectKind::StartApp) {
        job.kind = Job::Kind::StartApp;
        if (const StreamEntry* castStream = domain_.findAnyCastStream();
            castStream != nullptr && effect.app != DESKTOP_APP) {
            Job prep;
            prep.kind = Job::Kind::PrepareCastApp;
            prep.cast = castStream->castRef;
            prep.launchAppEntry = catalog_.entryLocked(effect.app);
            prep.hasLaunchAppEntry = true;
            jobs_.push_back(std::move(prep));
        }
    } else if (effect.kind == DomainEffectKind::BringAppForward) {
        job.kind = Job::Kind::BringAppForward;
    } else if (effect.kind == DomainEffectKind::AskAppToClose) {
        job.kind = Job::Kind::AskAppToClose;
    } else if (effect.kind == DomainEffectKind::CancelAppStart) {
        job.kind = Job::Kind::CancelAppStart;
    } else {
        return;
    }
    jobs_.push_back(std::move(job));
}

void ScreenService::applyCastEffectLocked(const DomainEffect& effect) {
    Job job;
    job.cast = effect.cast;
    job.sound = effect.sound;
    job.reason = effect.reason;
    job.overlay = castOverlay_;
    job.captureStrategy = captureStrategy_;
    job.viewerCount = effect.viewerCount;
    if (effect.kind == DomainEffectKind::StartCast) {
        castPlay_ = ++castPlays_;
        castPicture_.reset();
        castFailure_.reset();
        job.kind = Job::Kind::StartCast;
        job.castPlay = castPlay_;
        if (const std::optional<AppRef> curApp = domain_.currentApp();
            curApp && *curApp != DESKTOP_APP) {
            job.launchAppEntry = catalog_.entryLocked(*curApp);
            job.hasLaunchAppEntry = true;
        }
    } else if (effect.kind == DomainEffectKind::SetCastSound) {
        job.kind = Job::Kind::SetCastSound;
    } else if (effect.kind == DomainEffectKind::UpdateCastRateTuning) {
        laneCoord_.lanes().setCastRateTuning(
            userCapBpsFor(effect.quickSettings.maxBitrateKbps),
            effect.quickSettings.pacingMode.value_or(PacingMode::Balanced));
        return;
    } else if (effect.kind == DomainEffectKind::StopCast) {
        castPlay_ = 0U;
        castOverlay_ = cast::StreamOverlayMode::Off;
        job.kind = Job::Kind::StopCast;
    } else if (effect.kind == DomainEffectKind::SendCastNotice) {
        job.kind = Job::Kind::SendCastNotice;
        job.noticeKind = effect.noticeKind;
        job.noticeText = effect.noticeLabel;
        job.noticeDurationMs = 4000U;
    } else {
        return;
    }
    jobs_.push_back(std::move(job));
}

void ScreenService::applyVirtualDisplayEffectLocked(const DomainEffect& effect) {
    if (effect.kind == DomainEffectKind::RestorePhysicalMonitors) {
        blanking_.requestRestore();
        return;
    }
    if (effect.kind == DomainEffectKind::AcquireVirtualDisplay) {
        VirtualDisplayAcquireSpec vspec;
        vspec.mode.width = effect.virtualWidth;
        vspec.mode.height = effect.virtualHeight;
        vspec.mode.virtualRefreshHz = effect.virtualRefreshHz;
        vspec.mode.hdr10 = effect.virtualHdr10;
        vspec.hdr10 = effect.virtualHdr10;
        vspec.wideColor = effect.virtualHdr10;
        if (const DisplaySourceState* disp = domain_.findDisplay(effect.displaySourceId)) {
            vspec.label = disp->label;
        } else {
            vspec.label = "Virtual Display";
        }
        if (const StreamEntry* entry = domain_.findStream(effect.streamId)) {
            vspec.clientIdentitySlot = deriveClientIdentitySlot("satellite", entry->ownerDeviceId);
        }
        pendingVirtualAcquires_.push_back(
            PendingVirtualAcquire{effect.streamId, effect.displaySourceId, std::move(vspec)});
        return;
    }
    if (effect.kind == DomainEffectKind::ReleaseVirtualDisplay && effect.virtualLeaseId != 0ULL) {
        pendingVirtualLeaseReleases_.push_back(effect.virtualLeaseId);
    }
}

void ScreenService::applyDomainEffectsLocked(const DomainEffects& effects) {
    const auto lookupDev = [this](DeviceRef ref) -> const LaneDeviceInfo* {
        if (const Device* dev = deviceOfLocked(ref)) { return &dev->laneInfo; }
        return nullptr;
    };
    for (const DomainEffect& effect : effects) {
        const DomainEffectKind k = effect.kind;
        if (k == DomainEffectKind::OpenNativeLane || k == DomainEffectKind::ReplaceNativeLane ||
            k == DomainEffectKind::UpdateNativeLanePicture ||
            k == DomainEffectKind::UpdateNativeLaneSound ||
            k == DomainEffectKind::UpdateNativeLaneRateTuning ||
            k == DomainEffectKind::CloseNativeLane) {
            laneCoord_.applyNativeLaneEffectLocked(effect, lookupDev);
        } else if (k == DomainEffectKind::StartApp || k == DomainEffectKind::BringAppForward ||
                   k == DomainEffectKind::AskAppToClose || k == DomainEffectKind::CancelAppStart) {
            applyAppEffectLocked(effect);
        } else if (k == DomainEffectKind::StartCast || k == DomainEffectKind::SetCastSound ||
                   k == DomainEffectKind::UpdateCastRateTuning || k == DomainEffectKind::StopCast ||
                   k == DomainEffectKind::SendCastNotice) {
            applyCastEffectLocked(effect);
        } else if (k == DomainEffectKind::RestorePhysicalMonitors ||
                   k == DomainEffectKind::AcquireVirtualDisplay ||
                   k == DomainEffectKind::ReleaseVirtualDisplay) {
            applyVirtualDisplayEffectLocked(effect);
        }
    }
}

void ScreenService::collectSessionPolicySyncsLocked(
    std::vector<PendingSessionPolicySync>& out) const {
    for (const ManagedStream& ms : domain_.managedStreams()) {
        const StreamEntry& s = ms.entry;
        if (s.transport != StreamTransport::NativeUdp || s.ownerDeviceId.empty()) { continue; }
        out.push_back(PendingSessionPolicySync{
            s.ownerDeviceId,
            s.inputPolicy.allowPointer || s.inputPolicy.allowKeyboard,
            s.inputPolicy.allowGamepad,
            s.displayKey,
        });
    }
}

void ScreenService::syncSessionPoliciesUnlocked(
    const std::vector<PendingSessionPolicySync>& syncs) {
    for (const PendingSessionPolicySync& u : syncs) {
        sessions_.setSessionInputPolicy(u.deviceId, u.interactive, u.gamepad, u.displayKey);
    }
}

// ---- Worker Helpers ----

void ScreenService::tickBlankConfirm() {
    bool rolledBack = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        rolledBack = blanking_.tickLocked(steadyNowMs());
    }
    if (!rolledBack) { return; }
    note(LogLevel::WARN,
         "Physical monitor blanking was not confirmed within the timeout; restoring displays");
    const auto res = PhysicalBlankingCoordinator::runRestoreOffLock(
        ports_.picture, topologyPort(), [this](const std::function<void()>& fn) { onPort(fn); });
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        physicalMonitorsBlanked_ = res.stillBlanked;
        domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
    }
    if (settings_.onBlankMonitorsRolledBack) { settings_.onBlankMonitorsRolledBack(); }
    configChanged_.store(true, std::memory_order_seq_cst);
    notifyChanged();
}

ScreenService::HostSupport ScreenService::refreshSupport() {
    PictureSupport picture = onPort([this] { return ports_.picture.support(); });
    const SoundSupport sound = onPort([this] { return ports_.sound.support(); });
    VirtualDisplayDriverInfo probedDriver = onPort([this] {
        return ports_.virtualDisplayPool != nullptr ? ports_.virtualDisplayPool->probeDriver()
                                                    : vdisplayPort().probeDriver();
    });
    std::vector<DisplayDescriptor> probedDisplays =
        onPort([this] { return topologyPort().listDisplays(); });
    const bool topoBlankSupported = topologyPort().supportsBlankingPhysical();
    const bool topoBlanked = topologyPort().physicalMonitorsBlanked();
    const HostMediaSupport was = mediaSupport();
    const MediaFault pictureFault = faultOf(picture.reason);
    const MediaFault soundFault = faultOf(sound.reason);
    const bool ready = pictureFault == MediaFault::None;
    picture.screen.hasAes = crypto_.aes256GcmAvailable();
    maxReferenceDistance_ = picture.maxReferenceDistance;
    if (picture.virtualDisplayDriver.id == VirtualDisplayDriverId::None &&
        probedDriver.id != VirtualDisplayDriverId::None) {
        picture.virtualDisplayDriver = std::move(probedDriver);
    }
    if (picture.displays.empty() && !probedDisplays.empty()) {
        picture.displays = std::move(probedDisplays);
    }
    if (pictureFault == MediaFault::BackendUnavailable) {
        note(LogLevel::WARN,
             "The screen cannot be shown now (" + std::to_string(picture.code) + ")");
    }
    if (soundFault == MediaFault::BackendUnavailable) {
        note(LogLevel::WARN,
             "The PC's sound cannot be taken now (" + std::to_string(sound.code) + ")");
    }
    change([&] {
        const uint8_t liveCaptured =
            sound.capturedChannels > 0U ? sound.capturedChannels : uint8_t{2U};
        const uint8_t hostMaxCh =
            sound.maxChannels > 0U
                ? sound.maxChannels
                : (sound.virtualSinkSupported ? static_cast<uint8_t>(PC_SOUND_MAX_CHANNELS)
                                              : liveCaptured);
        return domain_.onHostSoundAvailabilityChanged(soundFault == MediaFault::None, hostMaxCh,
                                                      liveCaptured);
    });
    change([&]() -> DomainEffects {
        if (pictureReason_.load(std::memory_order_seq_cst) != picture.reason) {
            pictureFailure_.store(PictureReason::None, std::memory_order_seq_cst);
        }
        if (soundReason_.load(std::memory_order_seq_cst) != sound.reason) {
            soundFailure_.store(SoundReason::None, std::memory_order_seq_cst);
        }
        if (!ready || pictureFailure_.load(std::memory_order_seq_cst) == PictureReason::None) {
            unavailable_ = picture.detail;
        }
        if (soundFault != MediaFault::None ||
            soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None) {
            soundUnavailable_ = sound.detail;
        }
        soundOutput_ = sound.outputName;
        encoderName_ = picture.encoderName;
        softwareEncoder_ = picture.softwareEncoder;
        fedoraStockMesa_ = picture.fedoraStockMesa;
        canChooseScreen_ = picture.canChooseScreen;
        virtualDisplayDriver_ = picture.virtualDisplayDriver;
        displays_ = picture.displays;
        hdr10Supported_ = picture.hdr10Supported || picture.screen.hdr10;
        blankPhysicalSupported_ = picture.blankPhysicalSupported || topoBlankSupported;
        physicalMonitorsBlanked_ = picture.physicalMonitorsBlanked || topoBlanked;
        soundVirtualSinkSupported_ = sound.virtualSinkSupported;
        soundVirtualSinkAvailable_ = sound.virtualSinkAvailable;
        soundMuteBreaksLoopback_ = sound.muteBreaksLoopback;
        soundPeriodMs_ = sound.periodMs > 0.0 ? sound.periodMs : 5.0;
        if (ready) {
            rawHostScreen_ = picture.screen;
            physicalScreenWidth_ = picture.screen.width;
            physicalScreenHeight_ = picture.screen.height;
            physicalScreenRefreshHz_ = picture.screen.refreshHz;
        }
        pictureReason_.store(picture.reason, std::memory_order_seq_cst);
        soundReason_.store(sound.reason, std::memory_order_seq_cst);

        const CapabilityResolverInputs capIn = capabilityInputsLocked();
        recomputeStrategyDecisions(capIn, displayDecision_, soundDecision_);
        captureStrategy_ = (picture.captureStrategy == CaptureStrategy::Virtual ||
                            isVirtualDisplayStrategy(displayDecision_.active))
                               ? CaptureStrategy::Virtual
                               : CaptureStrategy::Mirror;
        if (!ready) {
            domain_.setCapabilities(buildHostCapabilitiesState(
                capIn, displayDecision_, soundDecision_, domain_.capabilities()));
            domain_.syncPhysicalDisplays(displays_);
            return {};
        }
        hostScreen_ = effectiveHostScreenFor(capIn, displayDecision_.active);
        const CapabilityResolverInputs capAfter = capabilityInputsLocked();
        domain_.setCapabilities(buildHostCapabilitiesState(capAfter, displayDecision_,
                                                           soundDecision_, domain_.capabilities()));
        domain_.syncPhysicalDisplays(displays_);
        const HostScreen physHost =
            effectiveHostScreenFor(capAfter, DisplayStrategy::PhysicalMirror);
        const DisplayStrategy virtStrat = virtualDisplayDriver_.inDriverEncode
                                              ? DisplayStrategy::VirtualDriverEncode
                                              : DisplayStrategy::VirtualCapture;
        const HostScreen virtHost = effectiveHostScreenFor(capAfter, virtStrat);
        return domain_.onHostScreenChanged(physHost, virtHost,
                                           laneCoord_.freshStreamIdLocked(domain_));
    });
    if (worker_.joinable()) {
        castSupervisor_.get().onHostScreenRefreshed(*this, picture.screen, ready);
    }
    if (mediaSupport() != was) {
        sessions_.notifyScreenPolicyChanged();
        notifyChanged();
    }
    return {std::move(picture), sound};
}

void ScreenService::refreshApps() {
    if (settings_.discoverLocalGames) {
        onPort([this] { ports_.apps.setDiscoverLocalGames(settings_.discoverLocalGames()); });
    }
    std::vector<FoundApp> found = onPort([this] { return ports_.apps.list(); });
    std::vector<FoundApp> fullLib = onPort([this] { return ports_.apps.library(); });
    if (fullLib.empty()) { fullLib = found; }
    ScreenLibraryCatalog::ensureDesktopEntry(fullLib);
    const OnGameExit settingsOnGameExit =
        settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
    const uint64_t graceUs = waits_.launcherHandoffGrace.count() > 0
                                 ? static_cast<uint64_t>(waits_.launcherHandoffGrace.count())
                                 : 0ULL;
    size_t leftOut = 0U;
    change([&] {
        auto commit = catalog_.commitRefreshLocked(std::move(found), fullLib,
                                                   onGameExitOverride_.value_or(settingsOnGameExit),
                                                   graceUs, domain_);
        leftOut = commit.leftOut;
        return std::move(commit.effects);
    });
    if (leftOut != 0U) {
        note(LogLevel::WARN, std::to_string(leftOut) + " apps found no place in a list of " +
                                 std::to_string(MAX_APPS));
    }
}

void ScreenService::runJobs() {
    std::vector<Job> jobs;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        jobs.swap(jobs_);
    }
    auto& castSup = castSupervisor_.get();
    for (const Job& job : jobs) {
        if (job.kind == Job::Kind::SetCastOverlay) {
            onPort([&] { ports_.cast.setOverlay(job.cast, job.overlay); });
        } else if (job.kind == Job::Kind::PrepareCastApp && job.hasLaunchAppEntry) {
            const cast::LaunchAppInfo info = castSup.buildLaunchAppInfo(*this, job.launchAppEntry);
            onPort([&] { ports_.cast.prepareApp(job.cast, info); });
        } else if (job.kind == Job::Kind::SendCastNotice) {
            onPort([&] {
                ports_.cast.sendNotice(job.cast, job.noticeKind, job.noticeText,
                                       job.noticeDurationMs, job.viewerCount);
            });
        } else if (job.kind == Job::Kind::StartApp) {
            const std::optional<int64_t> failed =
                onPort([&] { return ports_.apps.start(job.appId); });
            if (failed) {
                note(LogLevel::WARN,
                     "An app could not be started (" + std::to_string(*failed) + ")");
                if (job.app != DESKTOP_APP) {
                    change([&] { return domain_.onAppStartFailed(job.app); });
                }
            }
        } else if (job.kind == Job::Kind::BringAppForward) {
            onPort([&] { ports_.apps.bringForward(job.appId); });
        } else if (job.kind == Job::Kind::AskAppToClose) {
            const AppCloseAttempt attempt =
                onPort([&] { return ports_.apps.askToClose(job.appId, job.force); });
            if (attempt == AppCloseAttempt::Refused) {
                change([&] { return domain_.onAppCloseRefused(job.app); });
            } else if (attempt == AppCloseAttempt::AlreadyStopped) {
                refreshApps();
            }
        } else if (job.kind == Job::Kind::CancelAppStart) {
            onPort([&] { ports_.apps.cancelStart(job.appId, job.force); });
        } else if (job.kind == Job::Kind::StartCast) {
            std::optional<cast::LaunchAppInfo> launchInfo;
            if (job.hasLaunchAppEntry) {
                launchInfo = castSup.buildLaunchAppInfo(*this, job.launchAppEntry);
            }
            const bool hostSoundOk =
                soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
            onPort([&] {
                ports_.cast.startWith(job.cast, job.castPlay, job.sound, job.overlay,
                                      job.captureStrategy, hostSoundOk, launchInfo,
                                      job.viewerCount);
            });
        } else if (job.kind == Job::Kind::SetCastSound) {
            onPort([&] { ports_.cast.setSound(job.cast, job.sound); });
        } else if (job.kind == Job::Kind::StopCast) {
            if (castSup.activeCast() && castSup.activeCast()->device == job.cast) {
                castSup.dropActiveMedia(*this, true);
            }
            onPort([&] { ports_.cast.stop(job.cast, job.reason); });
        }
    }
}

void ScreenService::convergeLanes() {
    const bool wanted = !stopping_.load(std::memory_order_seq_cst) && settings_.allowed() &&
                        pictureReason_.load(std::memory_order_seq_cst) == PictureReason::None;
    const bool portFlipped = laneCoord_.convergeLanes(
        wanted, settings_.port(), mutex_,
        [this] { change([this] { return domain_.cmdStopEverywhere(EndReason::Stopped); }); },
        [this] {
            pictureSupervisor_.get().detachPicture(*this);
            pictureSupervisor_.get().detachMultiPictures(*this);
            audioSupervisor_.get().detach(*this);
            castSupervisor_.get().dropActiveMedia(*this, true);
        });
    if (portFlipped) { sessions_.notifyScreenPolicyChanged(); }
}

void ScreenService::collectClosed() {
    std::vector<ScreenLanes::Closed> closed;
    std::vector<ScreenLanes::Closed> unasked;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        closed = laneCoord_.lanes().closed();
        for (const ScreenLanes::Closed& lane : closed) {
            if (laneCoord_.findCredentialsLocked(lane.streamId) != nullptr) {
                unasked.push_back(lane);
            }
        }
    }
    for (const ScreenLanes::Closed& lane : unasked) {
        change([&] {
            laneCoord_.eraseCredentialsLocked(lane.streamId);
            return domain_.onStreamFailed(lane.streamId, lane.reason);
        });
    }
    if (!unasked.empty()) {
        pictureSupervisor_.get().convergePicture(*this);
        pictureSupervisor_.get().convergeVirtualReleases(*this);
        audioSupervisor_.get().converge(*this);
    }
    const auto& picSup = pictureSupervisor_.get();
    const auto& audSup = audioSupervisor_.get();
    const std::lock_guard<TrackedMutex> lock(mutex_);
    for (const ScreenLanes::Closed& lane : closed) {
        if (!picSup.hasStream(lane.streamId) && !audSup.hasSubscriber(lane.streamId) &&
            lane.streamId != audSup.primaryStream()) {
            laneCoord_.lanes().forget(lane.streamId);
        }
    }
    laneCoord_.lanes().reclaim();
}

void ScreenService::failPicture(PictureReason reason, const std::string& detail) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    pictureFailure_.store(reason, std::memory_order_seq_cst);
    unavailable_ = detail;
}

void ScreenService::pictureWorks() {
    if (pictureFailure_.exchange(PictureReason::None, std::memory_order_seq_cst) ==
        PictureReason::None) {
        return;
    }
    const std::lock_guard<TrackedMutex> lock(mutex_);
    unavailable_.clear();
}

void ScreenService::failSound(SoundReason reason, int64_t code, const std::string& detail) {
    audioSupervisor_.get().detach(*this);
    note(LogLevel::WARN, "The PC's sound stopped (" + std::to_string(code) + ")");
    takeSoundAway(reason, detail);
}

void ScreenService::takeSoundAway(SoundReason reason, const std::string& detail) {
    change([&] {
        soundUnavailable_ = detail;
        soundFailure_.store(reason, std::memory_order_seq_cst);
        return domain_.onSoundFailed();
    });
    sessions_.notifyScreenPolicyChanged();
}

void ScreenService::giveSoundBack() {
    if (soundFailure_.exchange(SoundReason::None, std::memory_order_seq_cst) == SoundReason::None) {
        return;
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        soundUnavailable_.clear();
        domain_.capabilitiesMut().hostSoundAvailable =
            soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
    }
    sessions_.notifyScreenPolicyChanged();
}

void ScreenService::failStream(uint32_t stream, EndReason reason, const std::string& why) {
    note(LogLevel::ERR, "Stream " + std::to_string(stream) + ": " + why);
    change([&] { return domain_.onStreamFailed(stream, reason); });
    supportChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

void ScreenService::failCast(EndReason reason, const std::string& why) {
    CastRef device = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (const StreamEntry* cs = domain_.findAnyCastStream()) { device = cs->castRef; }
    }
    if (device == 0U) { return; }
    note(LogLevel::ERR, "Cast media failed: " + why);
    change([&] { return domain_.onCastFailed(device, reason); });
    supportChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

void ScreenService::watch() {
    if (laneCoord_.watchSender(mutex_)) { sessions_.notifyScreenPolicyChanged(); }
    pictureSupervisor_.get().watchPicture(*this);
    audioSupervisor_.get().watch(*this);
    std::vector<uint32_t> homeless;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        for (const auto& [id, cred] : laneCoord_.credentialsLocked()) {
            (void)cred;
            if (laneCoord_.lanes().find(id) == nullptr) { homeless.push_back(id); }
        }
    }
    for (const uint32_t id : homeless) {
        change([&] { return domain_.onStreamFailed(id, EndReason::EncoderFailed); });
    }
}

void ScreenService::answerConsent() {
    std::shared_ptr<std::promise<void>> asked;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        asked = consent_;
    }
    if (!asked) { return; }
    blockingRegion("screen.consent");
    waitingForConsent_.store(true, std::memory_order_seq_cst);
    const PictureSupport after = ports_.picture.requestConsent();
    waitingForConsent_.store(false, std::memory_order_seq_cst);
    if (after.reason == PictureReason::None) { note(LogLevel::INFO, "Screen permission granted"); }
    refreshSupport();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        consent_.reset();
    }
    asked->set_value();
}

std::shared_ptr<std::promise<ScreenCheck>> ScreenService::checkAskedFor() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return check_;
}

void ScreenService::answerCheck(const std::shared_ptr<std::promise<ScreenCheck>>& asked) {
    if (!asked) { return; }
    const ScreenCheck answer = selfCheckRunner_.get().runCheck(*this);
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        check_.reset();
    }
    asked->set_value(answer);
}

// ---- Narrow ISupervisorHost Implementations ----

void ScreenService::runOnPort(const std::function<void()>& fn) { onPort(fn); }

AudioConvergenceSnapshot ScreenService::snapshotAudioConvergence() {
    AudioConvergenceSnapshot snap;
    snap.soundHealthy = soundReason_.load(std::memory_order_seq_cst) == SoundReason::None &&
                        soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;
    snap.stopping = stopping_.load(std::memory_order_seq_cst);
    snap.configuredStrategy = configuredSoundStrategy();
    snap.effectiveStrategy = snap.configuredStrategy;
    if (!snap.soundHealthy || snap.stopping) { return snap; }

    std::optional<SoundStrategy> wantedSoundPref;
    const auto& activeCast = castSupervisor_.get().activeCast();
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        snap.plan = domain_.convergencePlan();

        if (activeCast && activeCast->srtpReady && activeCast->hasAudio &&
            activeCast->soundWanted) {
            if (CastLane* cast = laneCoord_.lanes().cast()) {
                AudioRouteMode castRoute = AudioRouteMode::WithStream;
                if (const StreamEntry* cs = domain_.findCastStream(activeCast->device)) {
                    castRoute = cs->audioRoute;
                }
                if (castRoute == AudioRouteMode::Both) { snap.anyRouteBoth = true; }
                snap.wanted.emplace(CAST_ATTACHMENT_ID,
                                    WantedAudioRuntime{2U, activeCast->audioPtimeMs,
                                                       activeCast->audioInbandFec, false, 0U,
                                                       castRoute, AudioSourceKind::SystemDefault,
                                                       0U, &cast->sound});
            }
        }
        for (const ManagedStream& ms : domain_.managedStreams()) {
            const StreamEntry& entry = ms.entry;
            if (entry.transport != StreamTransport::NativeUdp) { continue; }
            ScreenLane* lane = laneCoord_.lanes().find(entry.streamId);
            if (entry.params.audioChannels == 0U || lane == nullptr) { continue; }
            if (entry.audioRoute == AudioRouteMode::Off ||
                entry.audioRoute == AudioRouteMode::PcOnly) {
                continue;
            }
            if (entry.audioRoute == AudioRouteMode::Both) { snap.anyRouteBoth = true; }
            if ((entry.audioSource == AudioSourceKind::ProcessTree ||
                 entry.audioSource == AudioSourceKind::SystemExclude) &&
                entry.audioTargetPid != 0U && snap.wantedTargetPid == 0U) {
                snap.wantedSource = entry.audioSource;
                snap.wantedTargetPid = entry.audioTargetPid;
            }
            snap.wanted.emplace(entry.streamId,
                                WantedAudioRuntime{entry.params.audioChannels, 5U, false, false, 0U,
                                                   entry.audioRoute, entry.audioSource,
                                                   entry.audioTargetPid, &lane->sound});
            if (!wantedSoundPref) {
                if (entry.quickSettings.soundStrategy) {
                    wantedSoundPref = entry.quickSettings.soundStrategy;
                } else if (entry.soundStrategy != SoundStrategy::Auto) {
                    wantedSoundPref = entry.soundStrategy;
                }
            }
        }
        if (const auto& ext = external_.mediaLocked();
            ext && ext->req.audioChannels > 0U && ext->sink != nullptr) {
            snap.wanted.emplace(GAMESTREAM_ATTACHMENT_ID,
                                WantedAudioRuntime{ext->req.audioChannels, 5U, false, true,
                                                   external_.generationLocked(),
                                                   AudioRouteMode::WithStream,
                                                   AudioSourceKind::SystemDefault, 0U, nullptr});
        }
        if (!snap.anyRouteBoth && wantedSoundPref) {
            snap.effectiveStrategy =
                effectiveSoundStrategyFor(capabilityInputsLocked(), wantedSoundPref);
        }
    }
    return snap;
}

bool ScreenService::tryActivateExternalAudio(uint64_t externalGen, uint8_t channels) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return external_.tryActivateAudioLocked(externalGen, channels);
}

void ScreenService::onExternalAudioDetached() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        external_.onAudioDetachedLocked();
    }
    external_.notifyDetached();
}

void ScreenService::updateAudioRuntimeState(uint8_t capturedChannels, bool audioRecovering,
                                            bool soundStrategyLocked) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    domain_.capabilitiesMut().capturedAudioChannels = capturedChannels;
    domain_.capabilitiesMut().audioRecovering = audioRecovering;
    domain_.capabilitiesMut().soundStrategyLocked = soundStrategyLocked;
}

bool ScreenService::ensureLanesRunning() {
    if (!laneCoord_.lanes().running()) { convergeLanes(); }
    return laneCoord_.lanes().running();
}

HostScreen ScreenService::currentHostScreen() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return hostScreen_;
}

void ScreenService::openCastLane(const CastLaneSetup& setup) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    laneCoord_.lanes().openCast(setup);
}

void ScreenService::dropCastLane() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    laneCoord_.lanes().dropCast();
}

bool ScreenService::installCastSrtpKeys(uint64_t laneId, const SrtpKeyMaterial& keys) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return laneCoord_.lanes().installCastSrtpKeys(laneId, keys);
}

void ScreenService::setCastLaneSound(bool sound) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    laneCoord_.lanes().setCastSound(sound);
}

void ScreenService::detachCastFromPipelines() {
    auto& picSup = pictureSupervisor_.get();
    if (picSup.singlePicture().stream == CAST_ATTACHMENT_ID) { picSup.detachPicture(*this); }
    if (picSup.multiPictures().contains(CAST_ATTACHMENT_ID)) {
        picSup.detachMultiStream(*this, CAST_ATTACHMENT_ID);
    }
    auto& audSup = audioSupervisor_.get();
    if (audSup.hasSubscriber(CAST_ATTACHMENT_ID)) {
        audSup.removeSubscriber(*this, CAST_ATTACHMENT_ID);
    }
}

std::optional<CastRef> ScreenService::takePendingCastStop() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return std::exchange(pendingCastStop_, std::nullopt);
}

CastDiscoveryDemand ScreenService::takeCastDiscoveryDemand() {
    CastDiscoveryDemand d;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        d.asked = std::exchange(castAsked_, false);
        const StreamEntry* castStream = domain_.findAnyCastStream();
        d.activeCastRef = castStream != nullptr ? castStream->castRef : 0U;
        d.castPlay = castPlay_;
    }
    d.castChanged = castChanged_.exchange(false, std::memory_order_seq_cst);
    return d;
}

bool ScreenService::applyCastDiscoveryResult(uint32_t castPlay, CastSearch found,
                                             const std::optional<CastPicture>& picture,
                                             bool updateMetrics) {
    bool newlyBlocked = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (castPlay == castPlay_) {
            castPicture_ = picture;
            if (picture && laneCoord_.lanes().hasCast() && updateMetrics) {
                const cast::StreamFigures& f = picture->figures;
                const auto decodeUs =
                    static_cast<uint32_t>(std::max(0.0, f.decodeMs.value_or(0.0)) * 1000.0);
                const auto bufferUs =
                    static_cast<uint32_t>(std::max(0.0, f.bufferMs.value_or(0.0)) * 1000.0);
                const auto fpsMilli =
                    static_cast<uint32_t>(std::max(0.0, f.framesPerSecond.value_or(0.0)) * 1000.0);
                const uint64_t dropped = f.framesDropped.value_or(0U);
                laneCoord_.lanes().updateCastMetrics(decodeUs, bufferUs, fpsMilli, dropped);
            }
        }
        const StreamEntry* liveCast = domain_.findAnyCastStream();
        const CastRef inUse = liveCast != nullptr ? liveCast->castRef : 0U;
        std::erase_if(castKnown_, [inUse](const auto& known) { return known.first != inUse; });
        for (const CastDevice& device : found.found) { castKnown_[device.ref] = device; }
        newlyBlocked = found.blocked && !castSearch_.blocked;
        castSearch_ = std::move(found);
    }
    return newlyBlocked;
}

void ScreenService::onPhysicalDisplaysRestored(bool physicalBlanked) {
    if (!physicalBlanked) { topologyPort().setVirtualFramesDelivered(0ULL); }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blanking_.markRestoredLocked();
        physicalMonitorsBlanked_ = physicalBlanked;
        domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
    }
    blanking_.notifyRestored();
    notifyChanged();
}

std::vector<PendingVirtualAcquire> ScreenService::takePendingVirtualAcquires() {
    std::vector<PendingVirtualAcquire> batch;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    batch.swap(pendingVirtualAcquires_);
    return batch;
}

std::vector<uint64_t> ScreenService::takePendingVirtualLeaseReleases() {
    std::vector<uint64_t> leases;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    leases.swap(pendingVirtualLeaseReleases_);
    return leases;
}

bool ScreenService::streamStillExists(uint32_t streamId) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return domain_.findStream(streamId) != nullptr;
}

bool ScreenService::commitVirtualDisplayAcquired(uint32_t streamId, const std::string& sourceId,
                                                 VirtualDisplayHandle handle,
                                                 const VirtualDisplayHandleInfo& info) {
    bool stillAlive = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        stillAlive = (domain_.findStream(streamId) != nullptr);
        if (stillAlive) {
            domain_.onVirtualDisplayAcquired(sourceId, handle, info.width, info.height,
                                             info.refreshHz, info.hdr10);
        }
    }
    if (stillAlive) {
        sessions_.notifyScreenEpochMoved();
        notifyChanged();
    }
    return stillAlive;
}

void ScreenService::onVirtualDisplayAcquireFailed(const std::string& sourceId, EndReason reason) {
    change([&] { return domain_.onVirtualDisplayAcquireFailed(sourceId, reason); });
}

void ScreenService::onVirtualDisplayFirstFrames(const std::vector<std::string>& sourceIds) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    for (const std::string& did : sourceIds) { domain_.onVirtualDisplayFirstFrame(did); }
}

bool ScreenService::maybeBlankPhysicalMonitorsForVirtual(const std::string& osVirtualDisplayId,
                                                         uint64_t virtualFramesDelivered) {
    if (osVirtualDisplayId.empty()) { return false; }
    const bool configuredBlank = configuredBlankPhysicalMonitors();
    bool supported = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        supported = blankPhysicalSupported_;
    }
    if (!canBlankPhysicalMonitors(configuredBlank, supported, /*usingVirtualDisplay=*/true, true,
                                  virtualFramesDelivered)) {
        return false;
    }
    std::vector<std::string> activeIds;
    if (ports_.virtualDisplayPool != nullptr) {
        const auto live = onPort([this] { return ports_.virtualDisplayPool->activeDisplays(); });
        for (const auto& d : live) {
            if (!d.displayId.empty()) { activeIds.push_back(d.displayId); }
        }
    }
    if (activeIds.empty()) { activeIds.push_back(osVirtualDisplayId); }
    topologyPort().setVirtualFramesDelivered(virtualFramesDelivered);
    std::string blankErr;
    const bool blanked =
        onPort([&] { return topologyPort().blankPhysicalMonitorsList(activeIds, blankErr); });
    if (!blanked) {
        if (!blankErr.empty()) {
            note(LogLevel::WARN, "Physical monitor blanking skipped: " + blankErr);
        }
        return false;
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        physicalMonitorsBlanked_ = topologyPort().physicalMonitorsBlanked();
        domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
        if (physicalMonitorsBlanked_) { blanking_.beginPendingLocked(steadyNowMs()); }
    }
    notifyChanged();
    return true;
}

PictureConvergenceSnapshot ScreenService::snapshotPictureConvergence() {
    PictureConvergenceSnapshot snap;
    const auto& activeCast = castSupervisor_.get().activeCast();
    snap.castReady = activeCast.has_value() && activeCast->srtpReady;
    snap.hasEncodePool = hasEncodePool();
    snap.stopping = stopping_.load(std::memory_order_seq_cst);
    snap.pictureHealthy = pictureReason_.load(std::memory_order_seq_cst) == PictureReason::None;
    snap.maxReferenceDistance = maxReferenceDistance_;
    snap.configuredDisplayStrategy = configuredDisplayStrategy();
    snap.configuredMatchClientMode = configuredMatchClientMode();
    snap.configuredRefreshMultiplier = configuredRefreshMultiplier();
    snap.configuredBlankPhysicalMonitors = configuredBlankPhysicalMonitors();
    snap.configuredHdrMode = configuredHdrMode();
    snap.configuredPhysicalDisplayId = configuredPhysicalDisplayId();

    const std::lock_guard<TrackedMutex> lock(mutex_);
    snap.plan = domain_.convergencePlan();
    snap.hasExternalMedia = external_.hasActiveLocked();
    snap.externalPictureGen = external_.pictureGenLocked();
    snap.windowsBuild = domain_.capabilities().windowsBuild;
    snap.virtualDriverId = virtualDisplayDriver_.id;
    snap.blankPhysicalSupported = blankPhysicalSupported_;
    const CapabilityResolverInputs capIn = capabilityInputsLocked();
    const DisplayStrategy resolvedDefaultStrategy =
        effectiveDisplayStrategyFor(capIn, std::nullopt);

    for (const ManagedStream& ms : domain_.managedStreams()) {
        const StreamEntry& entry = ms.entry;
        if (entry.transport != StreamTransport::NativeUdp || !entry.params.video ||
            laneCoord_.lanes().find(entry.streamId) == nullptr) {
            continue;
        }
        WantedVideoRuntime w;
        w.streamId = entry.streamId;
        w.params = entry.params;
        w.video = *entry.params.video;
        w.quickSettings = entry.quickSettings;
        w.hdrMode = (snap.configuredHdrMode != HdrMode::Sdr && entry.quickSettings.hdr)
                        ? *entry.quickSettings.hdr
                        : snap.configuredHdrMode;
        w.effectiveDisplayStrategy =
            entry.quickSettings.displayStrategy
                ? effectiveDisplayStrategyFor(capIn, entry.quickSettings.displayStrategy)
                : resolvedDefaultStrategy;
        w.matchClientMode = snap.configuredMatchClientMode;
        w.refreshMultiplier = snap.configuredRefreshMultiplier;
        w.viewerDeviceId = entry.ownerDeviceId;
        w.displaySourceId =
            entry.displaySourceId.empty() ? std::string("primary") : entry.displaySourceId;
        w.displayKind = entry.displayKind;
        w.viewer = entry.baseViewer;
        w.allocatingDisplay = (entry.state == StreamLifecycleState::AllocatingDisplay);
        if (const DisplaySourceState* disp = domain_.findDisplay(entry.displaySourceId)) {
            w.virtualLeaseId = disp->virtualLeaseId;
            w.nonPrimaryAttach = (disp->kind == DisplaySourceKind::Physical && !disp->primary &&
                                  entry.displaySourceId != "primary");
        }
        snap.wantedMulti.emplace(entry.streamId, std::move(w));
    }

    if (snap.castReady && (snap.hasEncodePool || !snap.wantedMulti.empty())) {
        WantedVideoRuntime cw;
        cw.streamId = CAST_ATTACHMENT_ID;
        cw.isCast = true;
        cw.video = activeCast->video;
        cw.hdrMode = HdrMode::Sdr;
        cw.effectiveDisplayStrategy = resolvedDefaultStrategy;
        cw.matchClientMode = snap.configuredMatchClientMode;
        cw.refreshMultiplier = snap.configuredRefreshMultiplier;
        if (const StreamEntry* cs = domain_.findCastStream(activeCast->device)) {
            cw.displaySourceId = cs->displaySourceId;
            cw.displayKind = cs->displayKind;
            if (const DisplaySourceState* disp = domain_.findDisplay(cs->displaySourceId)) {
                cw.virtualLeaseId = disp->virtualLeaseId;
            }
        }
        if (cw.displaySourceId.empty()) {
            const std::string primary = domain_.primaryPhysicalDisplayId();
            cw.displaySourceId = primary.empty() ? std::string("primary") : primary;
        }
        snap.wantedMulti.emplace(CAST_ATTACHMENT_ID, std::move(cw));
    }

    if (snap.castReady) {
        WantedVideoRuntime cw;
        cw.streamId = CAST_ATTACHMENT_ID;
        cw.isCast = true;
        cw.video = activeCast->video;
        cw.effectiveDisplayStrategy = resolvedDefaultStrategy;
        cw.matchClientMode = snap.configuredMatchClientMode;
        cw.refreshMultiplier = snap.configuredRefreshMultiplier;
        cw.hdrMode = snap.configuredHdrMode;
        snap.wantedCastSingle = std::move(cw);
    }
    if (const auto& ext = external_.mediaLocked(); ext && !snap.stopping && snap.pictureHealthy) {
        WantedVideoRuntime ew;
        ew.streamId = GAMESTREAM_ATTACHMENT_ID;
        ew.isExternal = true;
        ew.video = ext->req.video;
        ew.effectiveDisplayStrategy = (ext->req.displayStrategy == DisplayStrategy::Auto)
                                          ? resolvedDefaultStrategy
                                          : ext->req.displayStrategy;
        ew.matchClientMode = ext->req.matchClientMode;
        ew.refreshMultiplier = ext->req.refreshMultiplier;
        ew.hdrMode = ext->req.hdrMode;
        ew.externalBitrateBps = ext->req.initialBitrateBps;
        ew.externalSlot = ext->req.clientIdentitySlot;
        ew.externalGen = external_.generationLocked();
        const std::string primary = domain_.primaryPhysicalDisplayId();
        ew.displaySourceId = !snap.configuredPhysicalDisplayId.empty()
                                 ? snap.configuredPhysicalDisplayId
                                 : (primary.empty() ? std::string("primary") : primary);
        ew.displayKind = DisplaySourceKind::Physical;
        if (snap.hasEncodePool) { snap.wantedMulti.emplace(GAMESTREAM_ATTACHMENT_ID, ew); }
        snap.wantedExternalSingle = std::move(ew);
    }
    return snap;
}

bool ScreenService::hasAnyCastStream() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return domain_.findAnyCastStream() != nullptr;
}

PictureLink* ScreenService::bindLanePicture(uint32_t streamId, bool isCast, IPicturePort& orderPort,
                                            const SendLimits& limits, ScreenLane** outCursorLane) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    PictureLink* const link = isCast ? laneCoord_.lanes().setCastPicture(orderPort, limits)
                                     : laneCoord_.lanes().setPicture(streamId, orderPort, limits);
    if (outCursorLane != nullptr) {
        *outCursorLane = isCast ? nullptr : laneCoord_.lanes().find(streamId);
    }
    return link;
}

void ScreenService::clearLanePicture(uint32_t streamId, bool isCast) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (isCast) {
        laneCoord_.lanes().clearCastPicture();
    } else {
        laneCoord_.lanes().clearPicture(streamId);
    }
}

ScreenLane* ScreenService::findNativeLane(uint32_t streamId) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return laneCoord_.lanes().find(streamId);
}

bool ScreenService::tryActivateExternalPicture(uint64_t externalGen, bool inPlaceReconfigure,
                                               uint64_t bitrateBps, uint32_t fps,
                                               uint32_t maxFrameBytes) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return external_.tryActivatePictureLocked(externalGen, inPlaceReconfigure, bitrateBps, fps,
                                              maxFrameBytes);
}

void ScreenService::onExternalPictureDetached() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        external_.onPictureDetachedLocked();
    }
    external_.notifyDetached();
}

void ScreenService::recordActiveDisplayStrategy(DisplayStrategy activeStrategy,
                                                std::optional<DisplayStrategyPreference> viewerPref,
                                                bool physicalBlanked) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    const bool isPerViewerPhysicalOverride = (viewerPref == DisplayStrategyPreference::Physical &&
                                              configuredDisplayStrategy() == DisplayStrategy::Auto);
    if (activeStrategy != DisplayStrategy::Auto && !isPerViewerPhysicalOverride) {
        domain_.capabilitiesMut().activeDisplayStrategy = activeStrategy;
    }
    physicalMonitorsBlanked_ = physicalBlanked;
    domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
}

void ScreenService::onCastPictureFailed(EndReason reason, const std::string& why) {
    failCast(reason, why);
    castSupervisor_.get().dropActiveMedia(*this, true);
}

SelfCheckHostSupport ScreenService::refreshHostSupport() {
    const HostSupport host = refreshSupport();
    return SelfCheckHostSupport{host.picture, host.sound};
}

LivePictureProgress ScreenService::readLivePictureProgress(uint32_t streamId, bool isCast) {
    LivePictureProgress out;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (isCast) {
        if (const CastLane* lane = laneCoord_.lanes().cast()) {
            out.frames =
                static_cast<uint32_t>(lane->status.framesSent.load(std::memory_order_relaxed));
            out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
        }
    } else if (const ScreenLane* lane = laneCoord_.lanes().find(streamId)) {
        out.frames = static_cast<uint32_t>(lane->status.framesSent.load(std::memory_order_relaxed));
        out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
    }
    return out;
}

bool ScreenService::ensureLanesRunningForCheck() {
    laneCoord_.clearBindRetry();
    convergeLanes();
    return laneCoord_.lanes().running();
}

} // namespace satellite::screen
