// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_service.h"

#include "core/screen/vdisplay_mode_policy.h"
#include "core/session_service.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {

constexpr auto LOOK_EVERY = 250ms;
constexpr auto SENDER_STUCK_AFTER = 2s;
constexpr auto RECLAIM_AGAIN_AFTER = 20ms;
constexpr auto LAST_WORDS = 300ms;
constexpr auto ROOM_WAIT = 1s;
constexpr auto ROOM_LOOK_EVERY = 5ms;
constexpr auto CHECK_LOOK_EVERY = 50ms;

} // namespace

ScreenService::ScreenService(const ScreenPorts& ports, ScreenSettings settings,
                             SessionService& sessions, ScreenEpoch& epoch, ILogPort& log,
                             GfMultiplyAdd parityKernel, const ScreenWaits& waits,
                             std::shared_ptr<cast::CastMediaBridge> castMedia,
                             IScreenCryptoPort* crypto)
    : ports_(ports), settings_(std::move(settings)), waits_(waits), sessions_(sessions),
      epoch_(epoch), log_(log), wake_(std::make_shared<satellite::TimedWake>()),
      castMediaBridge_(std::move(castMedia)),
      lanes_(ports.socket, parityKernel,
             {[](void* wake) noexcept { static_cast<satellite::TimedWake*>(wake)->notify(); },
              wake_.get()}),
      domain_(epoch, static_cast<uint64_t>(waits.appCloses.count())),
      blankConfirm_(waits.blankConfirmTimeout.count()), poolWakePort_(orderWakeHub_),
      encodePool_(std::in_place, ports_.encodePoolFactories, &orderWakeHub_),
      audioSupervisor_(std::in_place), castSupervisor_(std::in_place),
      pictureSupervisor_(std::in_place), selfCheckRunner_(std::in_place),
      crypto_(crypto != nullptr ? *crypto : defaultScreenCryptoPort()) {
    if (castMediaBridge_) { castMediaBridge_->attachWake(wake_); }
}

ScreenService::~ScreenService() {
    joinWorker();
    if (castMediaBridge_) { castMediaBridge_->attachWake(nullptr); }
    for (auto& [id, device] : devices_) {
        (void)id;
        crypto_.secureZero(device.pairingKey.data(), device.pairingKey.size());
    }
}

void ScreenService::note(LogLevel level, const std::string& message) const {
    log_.logMsg(level, "screen", message);
}

uint64_t ScreenService::nowUs() const noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - startedAt_).count());
}

int64_t ScreenService::steadyNowMs() const noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
        .count();
}

IVirtualDisplayPort& ScreenService::vdisplayPort() noexcept {
    return ports_.virtualDisplay != nullptr ? *ports_.virtualDisplay : nullVirtualDisplay_;
}

IDisplayTopologyPort& ScreenService::topologyPort() noexcept {
    return ports_.topology != nullptr ? *ports_.topology : nullTopology_;
}

const IDisplayTopologyPort& ScreenService::topologyPort() const noexcept {
    if (ports_.topology != nullptr) { return *ports_.topology; }
    return nullTopology_;
}

DisplayStrategy ScreenService::configuredDisplayStrategy() const {
    return settings_.displayStrategy ? settings_.displayStrategy() : DisplayStrategy::Auto;
}

bool ScreenService::configuredMatchClientMode() const {
    return settings_.matchClientMode ? settings_.matchClientMode() : true;
}

RefreshMultiplier ScreenService::configuredRefreshMultiplier() const {
    return settings_.refreshMultiplier ? settings_.refreshMultiplier() : RefreshMultiplier::X2;
}

bool ScreenService::configuredBlankPhysicalMonitors() const {
    return settings_.blankPhysicalMonitors ? settings_.blankPhysicalMonitors() : false;
}

HdrMode ScreenService::configuredHdrMode() const {
    return settings_.hdrMode ? settings_.hdrMode() : HdrMode::Auto;
}

std::string ScreenService::configuredPhysicalDisplayId() const {
    return settings_.physicalDisplayId ? settings_.physicalDisplayId() : std::string();
}

SoundStrategy ScreenService::configuredSoundStrategy() const {
    return settings_.soundStrategy ? settings_.soundStrategy() : SoundStrategy::Auto;
}

OnGameExit ScreenService::configuredOnGameExit() const {
    if (onGameExitOverride_) { return *onGameExitOverride_; }
    return settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
}

SessionModeKind ScreenService::configuredSessionMode() const {
    if (sessionModeOverride_) { return *sessionModeOverride_; }
    return settings_.sessionMode ? settings_.sessionMode() : SessionModeKind::Auto;
}

std::string ScreenService::resolveActiveSessionModeLocked(const ScreenView& view,
                                                          SessionModeKind settingsMode) const {
    const SessionModeKind cfgMode = sessionModeOverride_.value_or(settingsMode);
    if (cfgMode == SessionModeKind::Game) { return "game"; }
    if (cfgMode == SessionModeKind::Desktop) { return "desktop"; }
    if (!view.app || *view.app == DESKTOP_APP) { return "desktop"; }
    const FoundApp& app = apps_.entry(*view.app);
    return app.sessionModeHint == "desktop" ? "desktop" : "game";
}

void ScreenService::recomputeStrategyDecisionsLocked(DisplayStrategyDecision& displayOut,
                                                     SoundStrategyDecision& soundOut) const {
    DisplayStrategyProbe dprobe;
    dprobe.platform = currentHostPlatform();
    dprobe.windowsBuild = dprobe.platform == HostPlatform::Windows ? WIN11_24H2_BUILD : 0U;
    if (virtualDisplayDriver_.id == VirtualDisplayDriverId::Satellite) {
        dprobe.satelliteVddInstalled = virtualDisplayDriver_.installed;
        dprobe.satelliteVddHealthy =
            virtualDisplayDriver_.installed &&
            virtualDisplayDriver_.versionState != DriverVersionState::Unhealthy &&
            virtualDisplayDriver_.versionState != DriverVersionState::Outdated;
        dprobe.satelliteVddInDriverEncode = virtualDisplayDriver_.inDriverEncode;
        dprobe.satelliteVddCaptureOnly = virtualDisplayDriver_.installed;
    } else if (virtualDisplayDriver_.id == VirtualDisplayDriverId::SudoVda ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::MttVdd) {
        dprobe.thirdPartyVddId = virtualDisplayDriver_.id;
        dprobe.thirdPartyVddAvailable = virtualDisplayDriver_.installed;
    } else if (virtualDisplayDriver_.id == VirtualDisplayDriverId::KWin ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Mutter ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Hyprland ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Sway ||
               virtualDisplayDriver_.id == VirtualDisplayDriverId::Gamescope) {
        dprobe.linuxVddId = virtualDisplayDriver_.id;
        dprobe.linuxVddAvailable = virtualDisplayDriver_.installed;
    } else if (virtualDisplayDriver_.id == VirtualDisplayDriverId::CgVirtualDisplay) {
        dprobe.macVddAvailable = virtualDisplayDriver_.installed;
    }
    const PictureReason picReason = pictureReason_.load(std::memory_order_seq_cst);
    dprobe.physicalDisplayAvailable =
        picReason != PictureReason::NoDisplay && picReason != PictureReason::NotOnThisSystem;
    dprobe.encoderAvailable =
        (rawHostScreen_.encoderCount != 0U || hostScreen_.encoderCount != 0U) &&
        picReason != PictureReason::NoEncoder && picReason != PictureReason::NotOnThisSystem;
    dprobe.hostDisplayHdr10 = hdr10Supported_;
    dprobe.hostEncoderHdr10 = hdr10Supported_;
    dprobe.blankPhysicalSupported = blankPhysicalSupported_;

    DisplayStrategyRequest dreq;
    dreq.configured = configuredDisplayStrategy();
    dreq.matchClientMode = configuredMatchClientMode();
    dreq.refreshMultiplier = configuredRefreshMultiplier();
    dreq.blankPhysicalMonitors = configuredBlankPhysicalMonitors();
    dreq.hdrMode = configuredHdrMode();
    dreq.viewerSupportsHdr10 = hdr10Supported_;
    displayOut = resolveDisplayStrategy(dprobe, dreq);

    SoundStrategyProbe sprobe;
    sprobe.platform = dprobe.platform;
    const SoundReason sndReason = soundReason_.load(std::memory_order_seq_cst);
    const bool sndSupported = faultOf(sndReason) != MediaFault::NotSupported;
    const bool sndAvailable = sndReason == SoundReason::None &&
                              soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;
    sprobe.virtualSinkSupported = soundVirtualSinkSupported_;
    sprobe.virtualSinkAvailable = soundVirtualSinkAvailable_ && sndAvailable;
    sprobe.loopbackSupported = sndSupported;
    sprobe.loopbackAvailable = sndAvailable;
    sprobe.muteBreaksLoopback = soundMuteBreaksLoopback_;
    sprobe.periodMs = soundPeriodMs_;
    soundOut = resolveSoundStrategy(sprobe, configuredSoundStrategy());
}

DisplayStrategy ScreenService::effectiveDisplayStrategyForLocked(
    std::optional<DisplayStrategyPreference> pref) const {
    DisplayStrategyDecision liveDisplay;
    SoundStrategyDecision liveSound;
    recomputeStrategyDecisionsLocked(liveDisplay, liveSound);
    const DisplayStrategy ownerCfg = configuredDisplayStrategy();
    if (ownerCfg != DisplayStrategy::Auto || !pref || *pref == DisplayStrategyPreference::Auto) {
        return liveDisplay.active;
    }
    if (*pref == DisplayStrategyPreference::Physical) {
        const PictureReason picReason = pictureReason_.load(std::memory_order_seq_cst);
        const bool physicalOk = picReason != PictureReason::NoDisplay &&
                                picReason != PictureReason::NotOnThisSystem &&
                                physicalScreenWidth_ >= 2U && physicalScreenHeight_ >= 2U;
        return physicalOk ? DisplayStrategy::PhysicalMirror : liveDisplay.active;
    }
    if (*pref == DisplayStrategyPreference::Virtual) {
        if (isVirtualDisplayStrategy(liveDisplay.active)) { return liveDisplay.active; }
        if (virtualDisplayDriver_.installed &&
            virtualDisplayDriver_.id != VirtualDisplayDriverId::None) {
            return virtualDisplayDriver_.inDriverEncode ? DisplayStrategy::VirtualDriverEncode
                                                        : DisplayStrategy::VirtualCapture;
        }
    }
    return liveDisplay.active;
}

SoundStrategy
ScreenService::effectiveSoundStrategyForLocked(std::optional<SoundStrategy> pref) const {
    DisplayStrategyDecision liveDisplay;
    SoundStrategyDecision liveSound;
    recomputeStrategyDecisionsLocked(liveDisplay, liveSound);
    const SoundStrategy ownerCfg = configuredSoundStrategy();
    if (ownerCfg != SoundStrategy::Auto || !pref || *pref == SoundStrategy::Auto) {
        return liveSound.active;
    }
    if (*pref == SoundStrategy::LoopbackShared) { return SoundStrategy::LoopbackShared; }
    if (*pref == SoundStrategy::VirtualSink) {
        const SoundReason sndReason = soundReason_.load(std::memory_order_seq_cst);
        const bool sndAvailable =
            sndReason == SoundReason::None &&
            soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;
        if (soundVirtualSinkSupported_ && soundVirtualSinkAvailable_ && sndAvailable) {
            return SoundStrategy::VirtualSink;
        }
    }
    return liveSound.active;
}

HostScreen ScreenService::effectiveHostScreenForLocked(DisplayStrategy activeStrategy) const {
    HostScreen out = rawHostScreen_;
    out.hdr10 = hdr10Supported_;
    out.hdrMode = configuredHdrMode();
    out.displayMode = activeStrategy;
    const bool virtualActive = isVirtualDisplayStrategy(activeStrategy);
    const bool matchClient = virtualActive && configuredMatchClientMode();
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
            virtualDisplayDriver_.maxRefreshHz > 0U ? virtualDisplayDriver_.maxRefreshHz : 240U;
        out.virtualRefreshHz = vddMaxHz;
        out.refreshHz = std::max(out.refreshHz, vddMaxHz);
    } else if (virtualActive && virtualDisplayDriver_.maxRefreshHz > 0U) {
        out.virtualRefreshHz = virtualDisplayDriver_.maxRefreshHz;
        out.refreshHz = std::max(out.refreshHz, virtualDisplayDriver_.maxRefreshHz);
    } else {
        out.virtualRefreshHz = out.refreshHz;
    }
    return out;
}

void ScreenService::syncDomainCapabilitiesLocked() {
    HostCapabilitiesState caps = domain_.capabilities();
    caps.platform = currentHostPlatform();
    caps.windowsBuild = caps.platform == HostPlatform::Windows ? WIN11_24H2_BUILD : 0U;
    caps.configuredDisplayStrategy = configuredDisplayStrategy();
    caps.matchClientMode = configuredMatchClientMode();
    caps.refreshMultiplier = configuredRefreshMultiplier();
    caps.hdrMode = configuredHdrMode();
    caps.blankPhysicalMonitors = configuredBlankPhysicalMonitors();
    caps.rawHostScreen = rawHostScreen_;
    caps.physicalEnvelope = effectiveHostScreenForLocked(DisplayStrategy::PhysicalMirror);
    const DisplayStrategy virtStrat = virtualDisplayDriver_.inDriverEncode
                                          ? DisplayStrategy::VirtualDriverEncode
                                          : DisplayStrategy::VirtualCapture;
    caps.virtualEnvelope = effectiveHostScreenForLocked(virtStrat);
    caps.virtualDisplayDriver = virtualDisplayDriver_;
    caps.virtualDisplayPoolReady =
        virtualDisplayDriver_.installed &&
        virtualDisplayDriver_.versionState != DriverVersionState::Outdated &&
        virtualDisplayDriver_.versionState != DriverVersionState::Unhealthy;
    if (ports_.virtualDisplayPool != nullptr) {
        caps.maxVirtualDisplays = ports_.virtualDisplayPool->maxDisplays();
    } else if (virtualDisplayDriver_.maxDisplays > 0U) {
        caps.maxVirtualDisplays = virtualDisplayDriver_.maxDisplays;
    }
    const SoundReason sndReason = soundReason_.load(std::memory_order_seq_cst);
    caps.hostSoundAvailable = faultOf(sndReason) == MediaFault::None &&
                              soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None;
    caps.configuredSoundStrategy = configuredSoundStrategy();
    caps.activeSoundStrategy = soundDecision_.active;
    caps.soundFallbackFromMuteGuard = soundDecision_.fallbackFromMuteGuard;
    caps.activeDisplayStrategy = displayDecision_.active;
    caps.physicalMonitorsBlanked = physicalMonitorsBlanked_;
    domain_.setCapabilities(caps);
}

// ---- start and stop ----------------------------------------------------------------

void ScreenService::start() {
    if (worker_.joinable()) { return; }
    std::string recoveryErr;
    if (!topologyPort().recoverFromDirtyJournalOnStartup(recoveryErr)) {
        note(LogLevel::WARN, "Display topology crash recovery reported an error: " + recoveryErr);
    }
    const auto wakeFor = [this](std::atomic<bool>& what) {
        return [this, &what] {
            what.store(true, std::memory_order_seq_cst);
            wake_->notify();
        };
    };
    ports_.picture.setChangeCallback(wakeFor(supportChanged_));
    ports_.sound.setChangeCallback(wakeFor(supportChanged_));
    ports_.apps.setChangeCallback(wakeFor(appsChanged_));
    ports_.cast.setChangeCallback(wakeFor(castChanged_));
    ports_.cast.setFailedCallback([this](const CastEnding& ending) { endCast(ending); });
    refreshSupport();
    refreshApps();
    const HostMediaSupport support = mediaSupport();
    if (!support.screenSupported && !support.soundSupported) { return; }
    stopping_.store(false, std::memory_order_seq_cst);
    const auto body = [this] {
        const ScopedThreadRole role(ThreadRole::ScreenWorker);
        run();
    };
    worker_ = std::thread(body);
}

void ScreenService::stop() {
    if (!worker_.joinable()) { return; }
    stopExternalMedia();
    change([this] { return domain_.cmdStopEverywhere(EndReason::Shutdown); });
    joinWorker();
}

void ScreenService::joinWorker() noexcept {
    if (!worker_.joinable()) { return; }
    stopping_.store(true, std::memory_order_seq_cst);
    wake_->notify();
    worker_.join();
    ports_.cast.close();
}

bool ScreenService::aCallHangs() const noexcept {
    const int64_t since = onPortSince_.load(std::memory_order_seq_cst);
    return since != 0 &&
           Clock::now() - Clock::time_point{Clock::duration(since)} > waits_.portReturns;
}

LaneTrouble ScreenService::trouble() const noexcept {
    return {portTaken_.load(std::memory_order_seq_cst),
            aCallHangs() || senderStuck_.load(std::memory_order_seq_cst)};
}

HostMediaSupport ScreenService::mediaSupport() const noexcept {
    const PictureReason picture = pictureReason_.load(std::memory_order_seq_cst);
    const SoundReason sound = soundReason_.load(std::memory_order_seq_cst);
    const LaneTrouble now = trouble();
    const bool lane = !now.portTaken && !now.stoppedResponding;
    HostMediaSupport out;
    out.screenSupported = faultOf(picture) != MediaFault::NotSupported;
    out.screenAvailable = picture == PictureReason::None && lane;
    out.soundSupported = faultOf(sound) != MediaFault::NotSupported;
    out.soundAvailable = sound == SoundReason::None &&
                         soundFailure_.load(std::memory_order_seq_cst) == SoundReason::None && lane;
    return out;
}

HostMediaCapabilities ScreenService::hostCapabilities() {
    HostMediaCapabilities out;
    const std::lock_guard<TrackedMutex> lock(mutex_);
    DisplayStrategyDecision displayDecision{};
    SoundStrategyDecision soundDecision{};
    recomputeStrategyDecisionsLocked(displayDecision, soundDecision);

    out.screen.strategyConfigured = displayDecision.configured;
    out.screen.strategyActive = displayDecision.active;
    out.screen.strategies = displayDecision.strategies;
    out.screen.virtualDisplayDriver = virtualDisplayDriver_;
    out.screen.hdrMode = configuredHdrMode();
    out.screen.hdr10Supported = hdr10Supported_;
    out.screen.matchClientMode = configuredMatchClientMode();
    out.screen.refreshMultiplier = configuredRefreshMultiplier();
    out.screen.blankPhysicalSupported = blankPhysicalSupported_;
    out.screen.blankPhysicalEnabled = configuredBlankPhysicalMonitors();
    out.screen.encoderName = encoderName_;
    out.screen.softwareEncoder = softwareEncoder_;
    out.screen.displays = displays_;
    const size_t encCount = std::min<size_t>(hostScreen_.encoderCount, hostScreen_.encoders.size());
    out.screen.encoders.assign(hostScreen_.encoders.begin(),
                               hostScreen_.encoders.begin() +
                                   static_cast<std::ptrdiff_t>(encCount));
    uint32_t encMaxW = 0U;
    uint32_t encMaxH = 0U;
    for (const HostEncoder& enc : out.screen.encoders) {
        encMaxW = std::max(encMaxW, enc.maxWidth);
        encMaxH = std::max(encMaxH, enc.maxHeight);
    }
    if (virtualDisplayDriver_.installed &&
        virtualDisplayDriver_.id != VirtualDisplayDriverId::None) {
        out.screen.virtualDisplayMaxWidth =
            encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : uint32_t{7680U};
        out.screen.virtualDisplayMaxHeight =
            encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U) : uint32_t{4320U};
        out.screen.virtualDisplayMaxRefreshHz = virtualDisplayDriver_.maxRefreshHz;
    }
    uint32_t physMaxHz = physicalScreenRefreshHz_;
    for (const DisplayDescriptor& disp : displays_) {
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

void ScreenService::change(const std::function<DomainEffects()>& make) {
    bool moved = false;
    bool work = false;
    bool stopExt = false;
    std::vector<PendingSessionPolicySync> policySyncs;
    std::function<void()> onChange;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const uint32_t before = epoch_.current();
        const DomainEffects effects = make();
        applyDomainEffectsLocked(effects);
        for (const DomainEffect& eff : effects) {
            if (eff.kind == DomainEffectKind::SyncSessionInputPolicies) {
                collectSessionPolicySyncsLocked(policySyncs);
            } else if (eff.kind == DomainEffectKind::NotifyExternalStop) {
                stopExt = true;
            }
        }
        moved = epoch_.current() != before;
        work = moved || !effects.empty() || stopExt;
        if (moved) { onChange = changeCallback_; }
    }
    if (stopExt) { stopExternalRequested_.store(true, std::memory_order_release); }
    if (!policySyncs.empty()) { syncSessionPoliciesUnlocked(policySyncs); }
    if (work) { wake_->notify(); }
    if (moved) {
        sessions_.notifyScreenEpochMoved();
        if (onChange) { onChange(); }
    }
}

void ScreenService::setChangeCallback(std::function<void()> callback) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    changeCallback_ = std::move(callback);
}

void ScreenService::notifyChanged() {
    std::function<void()> onChange;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        onChange = changeCallback_;
    }
    if (onChange) { onChange(); }
}

DeviceRef ScreenService::refOfLocked(const std::string& deviceId) {
    Device& device = devices_[deviceId];
    if (device.ref == 0U) { device.ref = nextDevice_++; }
    return device.ref;
}

ScreenService::Device* ScreenService::deviceOfLocked(DeviceRef ref) {
    const auto it = std::find_if(devices_.begin(), devices_.end(),
                                 [ref](const auto& entry) { return entry.second.ref == ref; });
    return it == devices_.end() ? nullptr : &it->second;
}

const std::string* ScreenService::idOfLocked(DeviceRef ref) const {
    const auto it = std::find_if(devices_.begin(), devices_.end(),
                                 [ref](const auto& entry) { return entry.second.ref == ref; });
    return it == devices_.end() ? nullptr : &it->first;
}

uint32_t ScreenService::freshStreamIdLocked() const {
    uint32_t id = 0U;
    while (id == 0U || lanes_.find(id) != nullptr || streams_.contains(id) ||
           domain_.findStream(id) != nullptr) {
        id = nativeStreamId(crypto_.randomU32());
    }
    return id;
}

bool ScreenService::hasRoomLocked() const { return lanesUp_ && lanes_.liveCount() < MAX_LANES; }

bool ScreenService::hasActiveVideoDisplayOverrideLocked() const {
    for (const auto& [sid, stream] : streams_) {
        (void)sid;
        if (stream.params.video.has_value() && stream.quickSettings.displayStrategy.has_value()) {
            return true;
        }
    }
    return false;
}

void ScreenService::makeNativeLaneLocked(uint32_t streamId, DeviceRef deviceRef,
                                         const StreamParams& params, const QuickSettings& qs,
                                         const ViewerSalt& vSalt) {
    Stream& stream = streams_[streamId];
    stream.device = deviceRef;
    stream.params = params;
    stream.quickSettings = qs;
    crypto_.randomBytes(stream.salt.data(), stream.salt.size());
    const Device* device = deviceOfLocked(deviceRef);
    if (device == nullptr) { return; }
    stream.viewerTag = crypto_.viewerTag(vSalt);
    const auto key = [&](MediaDirection direction) {
        return crypto_.deriveMediaKey(device->pairingKey, stream.salt, vSalt, direction, streamId);
    };
    LaneSetup setup;
    setup.streamId = streamId;
    setup.cipher = params.cipher;
    setup.hostToClient = key(MediaDirection::HostToClient);
    setup.clientToHost = key(MediaDirection::ClientToHost);
    setup.viewer = {device->ipv4, params.viewerPort};
    setup.wireless = params.reportEveryFrames > 1U;
    setup.sound = params.audioChannels != 0U;
    setup.silence = waits_.silence;
    const bool opened = lanes_.open(setup) != nullptr;
    crypto_.secureZero(setup.hostToClient.data(), setup.hostToClient.size());
    crypto_.secureZero(setup.clientToHost.data(), setup.clientToHost.size());
    if (opened) {
        lanes_.setPictureRateTuning(streamId, userCapBpsFor(qs.maxBitrateKbps),
                                    qs.pacingMode.value_or(PacingMode::Balanced));
    }
    note(opened ? LogLevel::INFO : LogLevel::WARN,
         "Stream " + std::to_string(streamId) + (opened ? " offered" : " found no room"));
}

void ScreenService::applyNativeLaneEffectLocked(const DomainEffect& effect) {
    if (effect.kind == DomainEffectKind::OpenNativeLane ||
        effect.kind == DomainEffectKind::ReplaceNativeLane) {
        makeNativeLaneLocked(effect.streamId, effect.device, effect.params, effect.quickSettings,
                             effect.viewerSalt);
        return;
    }
    if (effect.kind == DomainEffectKind::CloseNativeLane) {
        lanes_.end(effect.streamId, effect.reason);
        streams_.erase(effect.streamId);
        note(LogLevel::INFO, "Stream " + std::to_string(effect.streamId) +
                                 " ended: " + endReasonName(effect.reason));
        return;
    }
    if (effect.kind == DomainEffectKind::UpdateNativeLanePicture) {
        if (auto it = streams_.find(effect.streamId); it != streams_.end()) {
            it->second.params = effect.params;
            it->second.quickSettings = effect.quickSettings;
        }
        return;
    }
    if (effect.kind == DomainEffectKind::UpdateNativeLaneSound) {
        lanes_.setSound(effect.streamId, effect.sound);
        if (auto it = streams_.find(effect.streamId); it != streams_.end()) {
            it->second.params = effect.params;
        }
        return;
    }
    if (effect.kind == DomainEffectKind::UpdateNativeLaneRateTuning) {
        if (auto it = streams_.find(effect.streamId); it != streams_.end()) {
            it->second.quickSettings = effect.quickSettings;
        }
        lanes_.setPictureRateTuning(effect.streamId,
                                    userCapBpsFor(effect.quickSettings.maxBitrateKbps),
                                    effect.quickSettings.pacingMode.value_or(PacingMode::Balanced));
    }
}

void ScreenService::applyAppEffectLocked(const DomainEffect& effect) {
    Job job;
    job.app = effect.app;
    job.appId = apps_.entry(effect.app).id;
    job.force = effect.force;
    if (effect.kind == DomainEffectKind::StartApp) {
        job.kind = Job::Kind::StartApp;
        if (const StreamEntry* castStream = domain_.findAnyCastStream();
            castStream != nullptr && effect.app != DESKTOP_APP) {
            Job prep;
            prep.kind = Job::Kind::PrepareCastApp;
            prep.cast = castStream->castRef;
            prep.launchAppEntry = apps_.entry(effect.app);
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
            job.launchAppEntry = apps_.entry(*curApp);
            job.hasLaunchAppEntry = true;
        }
    } else if (effect.kind == DomainEffectKind::SetCastSound) {
        job.kind = Job::Kind::SetCastSound;
    } else if (effect.kind == DomainEffectKind::UpdateCastRateTuning) {
        lanes_.setCastRateTuning(userCapBpsFor(effect.quickSettings.maxBitrateKbps),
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
        // SAT-P0-2: flag restore strictly before any ReleaseVirtualDisplay lease runs.
        restoreDisplaysRequested_.store(true, std::memory_order_release);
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
        // ERR-WIRE-06: never put caller.name into virtual display label!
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
    for (const DomainEffect& effect : effects) {
        const DomainEffectKind k = effect.kind;
        if (k == DomainEffectKind::OpenNativeLane || k == DomainEffectKind::ReplaceNativeLane ||
            k == DomainEffectKind::UpdateNativeLanePicture ||
            k == DomainEffectKind::UpdateNativeLaneSound ||
            k == DomainEffectKind::UpdateNativeLaneRateTuning ||
            k == DomainEffectKind::CloseNativeLane) {
            applyNativeLaneEffectLocked(effect);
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

void ScreenService::enrichMultiStreamViewLocked(DomainMultiStreamView& view) const {
    for (SessionSummary& sum : view.sessions) {
        if (sum.activeApp) {
            const FoundApp& app = apps_.entry(*sum.activeApp);
            sum.activeAppId = app.id;
            sum.activeAppName = app.name;
        }
        if (sum.includesCast && sum.castRef != 0U) {
            if (const auto cit = castKnown_.find(sum.castRef); cit != castKnown_.end()) {
                sum.castTargetName = cit->second.name;
            }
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

void ScreenService::promoteLibraryAppLocked(const std::string& appId) {
    if (apps_.find(appId).has_value()) { return; }
    const auto libIt = std::find_if(libraryApps_.begin(), libraryApps_.end(),
                                    [&](const FoundApp& a) { return a.id == appId; });
    if (libIt == libraryApps_.end()) { return; }
    pinnedAppId_ = libIt->id;
    std::vector<FoundApp> promoted;
    promoted.reserve(MAX_APPS);
    promoted.push_back(*libIt);
    for (const AppRef existing : apps_.shown()) {
        const FoundApp& e = apps_.entry(existing);
        if (e.id != libIt->id && e.id != DESKTOP_APP_ID) { promoted.push_back(e); }
    }
    (void)apps_.update(promoted, [this](AppRef app) { return domain_.namesApp(app); });
    (void)domain_.onAppsUpdated(apps_.presences(), apps_.revision());
}

// ---- what the routes ask ------------------------------------------------------------

std::vector<ShownApp> ScreenService::shownAppsLocked(const ScreenView& view) const {
    std::vector<ShownApp> out;
    for (const AppRef app : apps_.shown()) {
        ShownApp shown{apps_.entry(app), view.closing[app], view.closeState[app]};
        shown.app.running = view.apps[app].running;
        out.push_back(std::move(shown));
    }
    return out;
}

ScreenDocument ScreenService::view(const std::string& deviceId, DeviceRole callerRole) {
    // Lock-law: read config-backed settings BEFORE acquiring mutex_ (`screen.state`).
    const SessionModeKind settingsSessionMode =
        settings_.sessionMode ? settings_.sessionMode() : SessionModeKind::Auto;
    const OnGameExit settingsOnGameExit =
        settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
    const RefreshMultiplier refreshMult = configuredRefreshMultiplier();
    const HdrMode hdrMode = configuredHdrMode();

    const std::lock_guard<TrackedMutex> lock(mutex_);
    ScreenDocument out;
    const auto known = devices_.find(deviceId);
    const DeviceRef callerRef = known != devices_.end() ? known->second.ref : 0U;
    out.view = projectLegacyScreenView(domain_, callerRef);
    out.apps = shownAppsLocked(out.view);
    if (out.view.app) { out.app = apps_.entry(*out.view.app); }
    if (out.view.ended && out.view.ended->app) {
        out.endedApp = apps_.entry(*out.view.ended->app).id;
    }
    const auto cast = castKnown_.find(out.view.cast);
    if (cast != castKnown_.end()) { out.cast = cast->second; }

    const HostCapabilitiesState& caps = domain_.capabilities();
    out.capturedAudioChannels = caps.capturedAudioChannels;
    out.audioRecovering = caps.audioRecovering;
    out.soundStrategyLocked = caps.soundStrategyLocked;

    if (out.view.stream) {
        const auto sit = streams_.find(out.view.stream->id);
        if (sit != streams_.end()) {
            const Stream& stream = sit->second;
            out.salt = stream.salt;
            out.viewerTag = stream.viewerTag;
            out.port = lanes_.port();
            if (out.view.stream->params.video) { out.captureStrategy = captureStrategy_; }
            const SoundStrategy activeSoundStrat =
                effectiveSoundStrategyForLocked(stream.quickSettings.soundStrategy);
            out.soundStrategyActive = activeSoundStrat;

            StreamTelemetry tel;
            if (stream.params.video) {
                tel.codec = stream.params.video->codec;
                tel.hdr10 = stream.params.video->hdr10;
                tel.displayMode = stream.params.video->displayMode;
            }
            tel.strategyActive =
                effectiveDisplayStrategyForLocked(stream.quickSettings.displayStrategy);
            tel.soundStrategyActive = activeSoundStrat;
            tel.encoderName = encoderName_;
            tel.softwareEncoder = softwareEncoder_;
            if (const ScreenLane* lane = lanes_.find(out.view.stream->id)) {
                const uint64_t laneUs = lane->clockUs(Clock::now());
                tel.captureUs = lane->status.captureUs.load(std::memory_order_relaxed);
                tel.encodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
                tel.hostQueueUs = lane->status.hostQueueUs.load(std::memory_order_relaxed);
                tel.networkRttUs = lane->status.roundTripUs.load(std::memory_order_relaxed);
                tel.clientDecodeUs = lane->status.clientDecodeUs.load(std::memory_order_relaxed);
                tel.clientPipelineUs =
                    lane->status.clientPipelineUs.load(std::memory_order_relaxed);
                tel.fps = lane->status.sentFrames.inLastSecond(laneUs);
                tel.bitrateBps = lane->status.sentFrames.bitsInLastSecond(laneUs);
                tel.targetBitrateBps = lane->status.bitsPerSecond.load(std::memory_order_relaxed);
                if (lane->status.lossMeasured.load(std::memory_order_relaxed)) {
                    tel.lossPerMillion =
                        lane->status.lossPerMillion.load(std::memory_order_relaxed);
                }
            }
            out.telemetry = std::move(tel);
        }
    }
    out.sessionMode = resolveActiveSessionModeLocked(out.view, settingsSessionMode);
    out.onGameExit = onGameExitOverride_.value_or(settingsOnGameExit);
    out.cursorSeparate = out.view.stream && out.view.stream->params.video &&
                         out.view.stream->params.video->cursorChannel;
    out.refreshMultiplier = refreshMult;
    out.hdrMode = hdrMode;
    // ERR-WIRE-09: GET /api/screen ALWAYS projects caller-own streams ONLY (never peers).
    out.callerIsAdmin = false;
    out.multiStreamView = projectClientScreenMultiStream(domain_, callerRef, callerRole);
    enrichMultiStreamViewLocked(out.multiStreamView);
    out.multiStream = out.multiStreamView.snapshot;
    return out;
}

ScreenService::LibraryDocument ScreenService::library() {
    LibraryDocument doc;
    doc.catalogVersion = ports_.apps.catalogVersion();
    const std::lock_guard<TrackedMutex> lock(mutex_);
    doc.epoch = epoch_.current();
    if (!libraryApps_.empty()) {
        doc.apps = libraryApps_;
        for (FoundApp& app : doc.apps) {
            if (const std::optional<AppRef> ref = apps_.find(app.id)) {
                app.running = apps_.entry(*ref).running;
            }
        }
    } else {
        for (const AppRef ref : apps_.shown()) { doc.apps.push_back(apps_.entry(ref)); }
    }
    return doc;
}

ScreenService::LibraryDocument ScreenService::refreshAppsNow() {
    if (!worker_.joinable()) {
        refreshApps();
        return library();
    }
    appsChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
    return library();
}

ArtLookupResult ScreenService::lookupArt(std::string_view appId, AppArtVariant variant,
                                         std::string_view ifNoneMatch, bool allowFallback) {
    return ports_.apps.lookupArt(std::string(appId), appArtVariantName(variant), ifNoneMatch,
                                 allowFallback);
}

uint64_t ScreenService::catalogVersion() const { return ports_.apps.catalogVersion(); }

std::optional<AppArtFile> ScreenService::appArt(const std::string& appId,
                                                std::string_view variant) {
    ArtLookupResult res = lookupArt(appId, parseAppArtVariant(variant), {});
    if (res.status == ArtLookupStatus::Found && res.file && !res.file->bytes.empty()) {
        return std::move(res.file);
    }
    return std::nullopt;
}

ScreenPut ScreenService::resolveLocked(const ScreenRequest& request) const {
    ScreenPut write;
    if (request.app) { write.app = apps_.find(*request.app).value_or(UNLISTED_APP); }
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

ScreenAnswer ScreenService::put(const ScreenCaller& caller, const ScreenRequest& request) {
    const uint64_t grant = sessions_.screenGrantOf(caller.deviceId);
    if (grant == 0U) { return ScreenAnswer::NotGranted; }
    const bool mayMakeStream = request.viewer || request.video == PictureTarget::Self ||
                               request.audio == SoundTarget::Self;
    const auto giveUpAt = Clock::now() + ROOM_WAIT;
    PutResult result = PutResult::Ok;
    bool written = false;
    bool soundIsBack = false;
    const auto write = [&]() -> DomainEffects {
        if (mayMakeStream && !hasRoomLocked()) { return {}; }
        written = true;
        bool metaMoved = false;
        if (request.sessionMode && sessionModeOverride_ != request.sessionMode) {
            sessionModeOverride_ = request.sessionMode;
            metaMoved = true;
        }
        if (request.onGameExit && onGameExitOverride_ != request.onGameExit) {
            onGameExitOverride_ = request.onGameExit;
            domain_.setOnGameExit(*request.onGameExit);
            metaMoved = true;
        }
        if (request.app) { promoteLibraryAppLocked(*request.app); }

        const DeviceRef ref = refOfLocked(caller.deviceId);
        Device& device = devices_[caller.deviceId];
        device.name = caller.name;
        device.pairingKey = caller.pairingKey;
        device.ipv4 = caller.ipv4;

        const ScreenPut resolvedPut = resolveLocked(request);
        const uint32_t freshNativeId = freshStreamIdLocked();
        uint32_t freshCastId = 0U;
        if (request.video == PictureTarget::Cast) {
            freshCastId = freshStreamIdLocked();
            while (freshCastId == freshNativeId) { freshCastId = freshStreamIdLocked(); }
        }
        const DomainLegacyPutOutcome outcome =
            domain_.cmdLegacyPut(ref, caller.deviceId, caller.name, caller.role, resolvedPut,
                                 freshNativeId, nowUs(), freshCastId);
        result = outcome.result;
        if (result == PutResult::Ok) {
            device.grant = grant;
            if (const uint32_t sid = domain_.activeStreamOf(ref); sid != 0U) {
                const QuickSettings activeQs =
                    domain_.streamQuickSettings(sid).value_or(QuickSettings{});
                if (const auto it = streams_.find(sid); it != streams_.end()) {
                    if (it->second.quickSettings.soundStrategy != activeQs.soundStrategy) {
                        metaMoved = true;
                    }
                    it->second.quickSettings = activeQs;
                }
                lanes_.setPictureRateTuning(sid, userCapBpsFor(activeQs.maxBitrateKbps),
                                            activeQs.pacingMode.value_or(PacingMode::Balanced));
            }
            if (metaMoved) { epoch_.move(); }
            if (outcome.asksForSound &&
                soundFailure_.exchange(SoundReason::None, std::memory_order_seq_cst) !=
                    SoundReason::None) {
                soundUnavailable_.clear();
                domain_.capabilitiesMut().hostSoundAvailable =
                    soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
                soundIsBack = true;
            }
        }
        return outcome.effects;
    };
    change(write);
    while (!written) {
        if (Clock::now() >= giveUpAt) { return ScreenAnswer::NotReady; }
        std::this_thread::sleep_for(ROOM_LOOK_EVERY);
        change(write);
    }
    if (!sessions_.holdsScreenGrant(caller.deviceId)) {
        const bool sentToTv = request.video == PictureTarget::Cast;
        onSessionsEnded({{caller.deviceId, grant}},
                        sentToTv ? SessionEnding::Kicked : SessionEnding::Closed);
        return ScreenAnswer::NotGranted;
    }
    if (soundIsBack) { sessions_.notifyScreenPolicyChanged(); }
    switch (result) {
    case PutResult::Ok:
        return ScreenAnswer::Ok;
    case PutResult::UnknownApp:
        return ScreenAnswer::UnknownApp;
    case PutResult::UnknownTarget:
        return ScreenAnswer::UnknownTarget;
    case PutResult::ViewerNeeded:
        return ScreenAnswer::ViewerNeeded;
    case PutResult::NothingPlayable:
        return ScreenAnswer::NothingPlayable;
    }
    return ScreenAnswer::Ok;
}

DomainCloseResult ScreenService::closeAppV8(const std::string& deviceId, DeviceRole role,
                                            const std::string& appId, bool force) {
    if (isAppIdDenylisted(appId)) { return DomainCloseResult::NotClosable; }
    DomainCloseResult result = DomainCloseResult::Ok;
    change([&]() -> DomainEffects {
        const std::optional<AppRef> found = apps_.find(appId);
        if (found) {
            const FoundApp& entry = apps_.entry(*found);
            if (*found == DESKTOP_APP || !entry.closable || isAppIdDenylisted(entry.id) ||
                isProcessNameDenylisted(entry.name)) {
                result = DomainCloseResult::NotClosable;
                return {};
            }
        }
        const auto known = devices_.find(deviceId);
        const DeviceRef caller = known != devices_.end() ? known->second.ref : 0U;
        const DomainCloseAppOutcome outcome =
            domain_.cmdCloseApp(caller, role, found, nowUs(), force);
        result = outcome.result;
        return outcome.effects;
    });
    return result;
}

CloseResult ScreenService::closeApp(const std::string& deviceId, const std::string& appId,
                                    bool force) {
    switch (closeAppV8(deviceId, DeviceRole::Admin, appId, force)) {
    case DomainCloseResult::Ok:
        return CloseResult::Ok;
    case DomainCloseResult::UnknownApp:
        return CloseResult::UnknownApp;
    case DomainCloseResult::NotClosable:
    case DomainCloseResult::Forbidden:
        return CloseResult::NotClosable;
    }
    return CloseResult::NotClosable;
}

bool ScreenService::setCastOverlay(cast::StreamOverlayMode overlay) {
    bool appliedToCast = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        castOverlay_ = overlay;
        if (const StreamEntry* castStream = domain_.findAnyCastStream()) {
            Job job;
            job.kind = Job::Kind::SetCastOverlay;
            job.cast = castStream->castRef;
            job.overlay = overlay;
            jobs_.push_back(std::move(job));
            appliedToCast = true;
        }
    }
    if (appliedToCast) { wake_->notify(); }
    return appliedToCast;
}

bool ScreenService::startCastAdmin(const std::string& targetId, bool sound,
                                   cast::StreamOverlayMode overlay) {
    // WEB-CAST-07: enforce screen-sharing enabled gate on loopback/tray Cast launch.
    if (!settings_.allowed()) { return false; }
    bool ok = false;
    change([&]() -> DomainEffects {
        CastRef targetRef = 0U;
        for (const auto& [ref, dev] : castKnown_) {
            if (dev.target == targetId) {
                targetRef = ref;
                break;
            }
        }
        if (targetRef == 0U) { return {}; }
        castOverlay_ = overlay;
        const DomainCreateStreamOutcome outcome =
            domain_.cmdStartCastAdmin(targetRef, sound, freshStreamIdLocked(), nowUs());
        ok = (outcome.error == DomainError::None);
        return outcome.effects;
    });
    return ok;
}

bool ScreenService::sendCastNotice(const std::string& kind, const std::string& text,
                                   uint32_t durationMs, std::optional<uint32_t> viewerCount) {
    bool queued = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (const StreamEntry* castStream = domain_.findAnyCastStream()) {
            Job job;
            job.kind = Job::Kind::SendCastNotice;
            job.cast = castStream->castRef;
            job.noticeKind = kind;
            // D-66: keep label empty for standard Cast receiver pills when caller omitted text.
            job.noticeText = text;
            job.noticeDurationMs = durationMs;
            job.viewerCount = viewerCount;
            jobs_.push_back(std::move(job));
            queued = true;
        }
    }
    if (queued) { wake_->notify(); }
    return queued;
}

void ScreenService::stopShowing() {
    bool hasExt = false;
    change([this, &hasExt] {
        hasExt = externalMedia_.has_value();
        // ERR-WIRE-13: host operator stopShowing() emits EndReason::AdminStopped (14).
        return domain_.cmdStopEverywhere(EndReason::AdminStopped);
    });
    if (hasExt) {
        stopExternalRequested_.store(true, std::memory_order_release);
        wake_->notify();
    }
}

ScreenOverview ScreenService::restorePhysicalDisplays() {
    if (!worker_.joinable()) {
        std::string err;
        (void)ports_.picture.restorePhysicalDisplays();
        (void)topologyPort().restorePhysicalMonitors(err);
        {
            const std::lock_guard<TrackedMutex> lock(mutex_);
            blankConfirm_.cancel();
            physicalMonitorsBlanked_ = topologyPort().physicalMonitorsBlanked();
            domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
        }
        notifyChanged();
        return overview();
    }
    uint64_t targetGen = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        targetGen = restoreDisplaysDoneGen_ + 1U;
    }
    restoreDisplaysRequested_.store(true, std::memory_order_release);
    wake_->notify();
    {
        std::unique_lock<TrackedMutex> lock(mutex_);
        restoreDisplaysCv_.wait_for(
            lock, 5s, [this, targetGen] { return restoreDisplaysDoneGen_ >= targetGen; });
    }
    return overview();
}

void ScreenService::restorePhysicalDisplaysAsync() noexcept {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blankConfirm_.cancel();
    }
    restoreDisplaysRequested_.store(true, std::memory_order_release);
    wake_->notify();
}

ScreenOverview ScreenService::beginBlankMonitorsConfirmation() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blankConfirm_.beginPending(steadyNowMs());
    }
    wake_->notify();
    notifyChanged();
    return overview();
}

ScreenOverview ScreenService::confirmBlankMonitors() {
    bool confirmed = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        confirmed = blankConfirm_.confirm(steadyNowMs());
    }
    if (confirmed) { note(LogLevel::INFO, "Physical monitor blanking confirmed"); }
    notifyChanged();
    return overview();
}

void ScreenService::tickBlankConfirm() {
    bool rolledBack = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        rolledBack = blankConfirm_.tick(steadyNowMs());
    }
    if (!rolledBack) { return; }
    note(LogLevel::WARN,
         "Physical monitor blanking was not confirmed within the timeout; restoring displays");
    std::string err;
    onPort([this] { return ports_.picture.restorePhysicalDisplays(); });
    onPort([this, &err] { return topologyPort().restorePhysicalMonitors(err); });
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        physicalMonitorsBlanked_ = topologyPort().physicalMonitorsBlanked();
        domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
    }
    if (settings_.onBlankMonitorsRolledBack) { settings_.onBlankMonitorsRolledBack(); }
    configChanged_.store(true, std::memory_order_seq_cst);
    notifyChanged();
}

CastSearch ScreenService::castTargets(uint32_t askerIpv4) {
    if (!ports_.cast.supported() || !mediaSupport().screenSupported) { return {}; }
    CastSearch out;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        castAsked_ = true;
        out = castSearch_;
    }
    wake_->notify();
    out.searching = !out.blocked;
    out.found = withoutAsker(std::move(out.found), askerIpv4);

    const SessionService::ConnectionsSnapshot snap = sessions_.getConnectionsSnapshot();
    const std::vector<PairedDevice> paired =
        settings_.pairedDevices ? settings_.pairedDevices() : std::vector<PairedDevice>{};
    const auto classifyCastTier = [](const std::string& model) -> std::string {
        std::string lower = model;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower.find("google tv") != std::string::npos ||
            lower.find("android tv") != std::string::npos ||
            lower.find("shield") != std::string::npos ||
            lower.find("bravia") != std::string::npos ||
            lower.find("chromecast hd") != std::string::npos) {
            return "android-tv";
        }
        if (lower.find("audio") != std::string::npos ||
            lower.find("nest mini") != std::string::npos ||
            lower.find("home mini") != std::string::npos) {
            return "audio-only";
        }
        return "cast-os";
    };

    for (CastDevice& dev : out.found) {
        dev.capabilityTier = classifyCastTier(dev.model);
        dev.nativeDish.reset();
        for (const SessionService::ConnectionSnapshot& conn : snap.connections) {
            const std::optional<uint32_t> connIp = parseIpv4Nbo(conn.clientIP);
            if (!connIp) { continue; }
            if (std::find(dev.addresses.begin(), dev.addresses.end(), *connIp) ==
                dev.addresses.end()) {
                continue;
            }
            CastNativeMatch match;
            match.deviceId = conn.deviceId;
            match.name = conn.deviceName;
            match.online = true;
            for (const PairedDevice& pd : paired) {
                if (pd.id == conn.deviceId) {
                    match.platform = pd.platform;
                    if (!pd.name.empty()) { match.name = pd.name; }
                    break;
                }
            }
            dev.nativeDish = std::move(match);
            break;
        }
        if (!dev.nativeDish) {
            for (const PairedDevice& pd : paired) {
                const std::optional<uint32_t> lastIp = parseIpv4Nbo(pd.lastIP);
                if (!lastIp) { continue; }
                if (std::find(dev.addresses.begin(), dev.addresses.end(), *lastIp) ==
                    dev.addresses.end()) {
                    continue;
                }
                CastNativeMatch match;
                match.deviceId = pd.id;
                match.name = pd.name;
                match.online = false;
                match.platform = pd.platform;
                dev.nativeDish = std::move(match);
                break;
            }
        }
    }
    return out;
}

size_t ScreenService::streamCount() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return streams_.size();
}

bool ScreenService::hasActiveMedia() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return domain_.hasAnyActiveMedia() || externalMedia_.has_value();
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

ScreenOverview ScreenService::overview() {
    ScreenOverview out;
    out.allowed = settings_.allowed();
    out.support = mediaSupport();
    out.portInSettings = settings_.port();
    const auto orFailure = [](const auto& says, const auto& failure) {
        const auto reason = says.load(std::memory_order_seq_cst);
        return reason != decltype(reason){} ? reason : failure.load(std::memory_order_seq_cst);
    };
    const LaneTrouble now = trouble();
    const std::string physDisplayId = configuredPhysicalDisplayId();
    const bool matchClient = configuredMatchClientMode();
    const RefreshMultiplier refreshMult = configuredRefreshMultiplier();
    const bool blankEnabled = configuredBlankPhysicalMonitors();
    const HdrMode hdrMode = configuredHdrMode();

    const std::lock_guard<TrackedMutex> lock(mutex_);
    out.reason = lineReason(orFailure(pictureReason_, pictureFailure_), now);
    out.soundReason = lineReason(orFailure(soundReason_, soundFailure_), now);
    out.screen = hostScreen_;
    out.encoder = encoderName_;
    out.captureStrategy = captureStrategy_;
    out.softwareEncoder = softwareEncoder_;
    out.fedoraStockMesa = fedoraStockMesa_;
    out.canChooseScreen = canChooseScreen_;
    out.unavailable = unavailable_;
    out.soundUnavailable = soundUnavailable_;
    out.soundOutput = soundOutput_;
    DisplayStrategyDecision displayDecision{};
    SoundStrategyDecision soundDecision{};
    recomputeStrategyDecisionsLocked(displayDecision, soundDecision);
    out.displayStrategyConfigured = displayDecision.configured;
    out.displayStrategyActive =
        domain_.capabilities().activeDisplayStrategy != DisplayStrategy::Auto
            ? domain_.capabilities().activeDisplayStrategy
            : displayDecision.active;
    out.strategies = displayDecision.strategies;
    out.virtualDisplayDriver = virtualDisplayDriver_;
    out.matchClientMode = matchClient;
    out.refreshMultiplier = refreshMult;
    out.blankPhysicalSupported = blankPhysicalSupported_;
    out.blankPhysicalEnabled = blankEnabled;
    out.physicalMonitorsBlanked =
        physicalMonitorsBlanked_ || topologyPort().physicalMonitorsBlanked();
    const int64_t nowMs = steadyNowMs();
    out.blankConfirmPending = blankConfirm_.pending();
    out.blankConfirmRemainingMs = blankConfirm_.remainingMs(nowMs);
    out.hdrMode = hdrMode;
    out.hdr10Supported = hdr10Supported_;
    out.physicalDisplayId = physDisplayId;
    out.displays = displays_;
    out.soundStrategyConfigured = soundDecision.configured;
    out.soundStrategyActive = soundDecision.active;
    out.soundStrategies = soundDecision.strategies;
    out.soundFallbackFromMuteGuard = soundDecision.fallbackFromMuteGuard;
    out.soundPeriodMs = soundDecision.periodMs;
    out.capturedAudioChannels = domain_.capabilities().capturedAudioChannels;
    out.audioRecovering = domain_.capabilities().audioRecovering;
    out.soundStrategyLocked = domain_.capabilities().soundStrategyLocked;
    out.sendBufferBytes = sendBufferBytes();
    out.port = lanes_.port();

    const ScreenView state = projectLegacyScreenView(domain_, 0U);
    out.apps = shownAppsLocked(state);
    if (state.app) { out.app = apps_.entry(*state.app); }
    out.appStarting = state.appStarting;
    const ScreenPlaces places = domain_.legacyPlaces();
    out.picture = spotLocked(places.picture, places.castSender);
    out.sound = spotLocked(places.sound, places.castSender);
    out.soundRoute = state.soundRoute;
    for (const auto& [id, stream] : streams_) {
        ScreenOverview::Viewer viewer;
        const ScreenOverview::Spot device = spotLocked({Place::Kind::Device, stream.device}, 0U);
        viewer.deviceId = device.deviceId;
        viewer.name = device.name;
        viewer.stream = id;
        viewer.params = stream.params;
        if (const ScreenLane* lane = lanes_.find(id)) {
            viewer.opened = lane->status.opened.load(std::memory_order_relaxed);
            viewer.bitsPerSecond = lane->status.bitsPerSecond.load(std::memory_order_relaxed);
            viewer.roundTripUs = lane->status.roundTripUs.load(std::memory_order_relaxed);
            if (lane->status.lossMeasured.load(std::memory_order_relaxed)) {
                viewer.lossPerMillion = lane->status.lossPerMillion.load(std::memory_order_relaxed);
            }
            viewer.framesSent = lane->status.framesSent.load(std::memory_order_relaxed);
            viewer.bytesSent = lane->status.bytesSent.load(std::memory_order_relaxed);
            viewer.captureUs = lane->status.captureUs.load(std::memory_order_relaxed);
            viewer.encodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            viewer.hostQueueUs = lane->status.hostQueueUs.load(std::memory_order_relaxed);
            viewer.clientDecodeUs = lane->status.clientDecodeUs.load(std::memory_order_relaxed);
            viewer.clientPipelineUs = lane->status.clientPipelineUs.load(std::memory_order_relaxed);
            const uint64_t laneUs = lane->clockUs(Clock::now());
            viewer.sentFps = lane->status.sentFrames.inLastSecond(laneUs);
            viewer.sentBitsPerSecond = lane->status.sentFrames.bitsInLastSecond(laneUs);
            viewer.orderedFps = lane->status.orderedFps.load(std::memory_order_relaxed);
            if (stream.params.video) {
                viewer.orderedFps = std::min(viewer.orderedFps, stream.params.video->fps);
            }
            viewer.behind = lane->status.behind.load(std::memory_order_relaxed);
        }
        viewer.strategyActive = out.displayStrategyActive;
        viewer.soundStrategyActive =
            effectiveSoundStrategyForLocked(stream.quickSettings.soundStrategy);
        out.viewers.push_back(std::move(viewer));
    }
    const auto cast = castKnown_.find(state.cast);
    if (cast != castKnown_.end()) {
        out.cast = cast->second;
        CastPicture pic = castPicture_.value_or(CastPicture{});
        if (const CastLane* lane = lanes_.cast()) {
            CastSenderFigures sender;
            const uint64_t laneUs = lane->clockUs(Clock::now());
            sender.bitsPerSecond = lane->status.bitsPerSecond.load(std::memory_order_relaxed);
            sender.sentBitsPerSecond = lane->status.sentFrames.bitsInLastSecond(laneUs);
            sender.roundTripUs = lane->status.roundTripUs.load(std::memory_order_relaxed);
            if (lane->status.lossMeasured.load(std::memory_order_relaxed)) {
                sender.lossPerMillion = lane->status.lossPerMillion.load(std::memory_order_relaxed);
            }
            sender.framesSent = lane->status.framesSent.load(std::memory_order_relaxed);
            sender.bytesSent = lane->status.bytesSent.load(std::memory_order_relaxed);
            sender.captureUs = lane->status.captureUs.load(std::memory_order_relaxed);
            sender.encodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            sender.hostQueueUs = lane->status.hostQueueUs.load(std::memory_order_relaxed);
            sender.hdr10 = lane->status.hdr10.load(std::memory_order_relaxed);
            sender.sentFps = lane->status.sentFrames.inLastSecond(laneUs);
            sender.orderedFps = lane->status.orderedFps.load(std::memory_order_relaxed);
            sender.behind = lane->status.behind.load(std::memory_order_relaxed);
            pic.sender = sender;
        }
        out.castPicture = std::move(pic);
    }
    out.castDevices = castSearch_;
    if (Clock::now() - castFailedAt_ < waits_.castFailureStays) { out.castFailure = castFailure_; }
    out.multiStreamView = projectAdminOverview(domain_);
    enrichMultiStreamViewLocked(out.multiStreamView);
    out.multiStream = out.multiStreamView.snapshot;
    return out;
}

ScreenOverview ScreenService::chooseScreen() {
    std::shared_future<void> answer;
    if (worker_.joinable()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!consent_) {
            consent_ = std::make_shared<std::promise<void>>();
            consentAnswer_ = consent_->get_future().share();
        }
        answer = consentAnswer_;
    }
    if (!answer.valid()) { return overview(); }
    wake_->notify();
    answer.wait_for(waits_.consentAnswersWithin);
    return overview();
}

ScreenCheck ScreenService::check() {
    std::shared_future<ScreenCheck> answer;
    if (worker_.joinable()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!check_) {
            check_ = std::make_shared<std::promise<ScreenCheck>>();
            checkAnswer_ = check_->get_future().share();
        }
        answer = checkAnswer_;
    }
    ScreenCheck out;
    if (!answer.valid()) {
        const PictureReason why = pictureReason_.load(std::memory_order_seq_cst);
        const std::lock_guard<TrackedMutex> lock(mutex_);
        out.fail(stepOf(why), reasonName(why), unavailable_);
        return out;
    }
    wake_->notify();
    const auto started = Clock::now();
    const auto consentGiveUpAt = started + waits_.consentAnswersWithin;
    auto giveUpAt = started + waits_.checkAnswersWithin;
    while (answer.wait_for(CHECK_LOOK_EVERY) != std::future_status::ready) {
        const auto now = Clock::now();
        if (waitingForConsent_.load(std::memory_order_seq_cst)) {
            giveUpAt = now + waits_.checkAnswersWithin;
            if (now < consentGiveUpAt) { continue; }
        } else if (!aCallHangs() && now < giveUpAt) {
            continue;
        }
        const CheckStep step = checkStep_.load(std::memory_order_seq_cst);
        out.fail(step == CheckStep::None ? CheckStep::Capture : step, NOT_RESPONDING);
        return out;
    }
    return answer.get();
}

// ---- what the sessions tell ----------------------------------------------------------

DomainEffects ScreenService::endSessionLocked(const EndedSession& session, SessionEnding how) {
    const auto known = devices_.find(session.deviceId);
    if (known == devices_.end()) { return {}; }
    if (known->second.grant > session.grant) { return {}; }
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
        crypto_.secureZero(known->second.pairingKey.data(), known->second.pairingKey.size());
        devices_.erase(known);
        return effects;
    }
    }
    return domain_.onSessionEnded(ref, EndReason::SessionClosed);
}

void ScreenService::onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) {
    for (const EndedSession& session : ended) {
        change([&] { return endSessionLocked(session, how); });
    }
}

void ScreenService::onScreenGrantLost(const EndedSession& session) {
    onSessionsEnded({session}, SessionEnding::Closed);
}

void ScreenService::onScreenPolicyChanged() {
    if (!settings_.allowed()) {
        change([this] { return domain_.cmdStopEverywhere(EndReason::DisabledByHost); });
    } else if (!mediaSupport().screenAvailable) {
        change([this] { return domain_.cmdStopEverywhere(EndReason::EncoderFailed); });
    }
    wake_->notify();
}

void ScreenService::settingsChanged() {
    configChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

// ---- external media attachment (opt-in GameStream host) ------------------------

void ScreenService::launchExternalApp(const std::string& appId) {
    if (appId.empty() || appId == DESKTOP_APP_ID) { return; }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        Job job;
        job.kind = Job::Kind::StartApp;
        job.app = DESKTOP_APP;
        job.appId = appId;
        jobs_.push_back(std::move(job));
    }
    wake_->notify();
}

bool ScreenService::startExternalMedia(const ExternalMediaRequest& req, IExternalMediaSink* sink) {
    if (sink == nullptr) { return false; }
    const std::string physDisplayId = configuredPhysicalDisplayId();
    // Lock-law: callers (GameStream) may hold gamestream.media_cfg; never call
    // sessions_.notifyScreenEpochMoved() (service.state) synchronously here!
    bool moved = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const uint32_t before = epoch_.current();
        ++externalGen_;
        externalMedia_ = ActiveExternalMedia{req, sink};
        DomainEffects effects =
            domain_.cmdUnregisterExternalPeer(GAMESTREAM_ATTACHMENT_ID, EndReason::Restarted)
                .effects;
        const DomainCreateStreamOutcome reg = domain_.cmdRegisterExternalPeer(
            GAMESTREAM_ATTACHMENT_ID, "gamestream", "Moonlight / GameStream", physDisplayId,
            req.video, req.audioChannels > 0U, req.audioChannels, nowUs());
        effects.insert(effects.end(), reg.effects.begin(), reg.effects.end());
        if (req.launchApp && !req.appId.empty() && req.appId != DESKTOP_APP_ID) {
            Job job;
            job.kind = Job::Kind::StartApp;
            job.app = DESKTOP_APP;
            job.appId = req.appId;
            jobs_.push_back(std::move(job));
        }
        applyDomainEffectsLocked(effects);
        moved = (epoch_.current() != before);
    }
    if (moved) { externalEpochMoved_.store(true, std::memory_order_release); }
    wake_->notify();
    notifyChanged();
    return true;
}

bool ScreenService::updateExternalMedia(const ExternalMediaRequest& req) {
    bool needsImmediateKeyframe = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!externalMedia_) { return false; }
        const ExternalMediaRequest& prev = externalMedia_->req;
        needsImmediateKeyframe = (prev.video == req.video && prev.hdrMode == req.hdrMode &&
                                  prev.displayStrategy == req.displayStrategy &&
                                  prev.matchClientMode == req.matchClientMode &&
                                  prev.refreshMultiplier == req.refreshMultiplier);
        externalMedia_->req = req;
    }
    externalPictureSink_.setTargetBitrateBps(req.initialBitrateBps);
    if (needsImmediateKeyframe) {
        externalPictureSink_.requestKeyframe();
        ports_.picture.orderChanged();
    }
    wake_->notify();
    return true;
}

void ScreenService::stopExternalMedia() {
    externalPictureSink_.detachSink();
    externalSoundSink_.detachSink();
    // Lock-law: callers (GameStream) may hold gamestream.media_cfg; defer session epoch
    // notification onto ScreenWorker so gamestream.media_cfg -> service.state never occurs.
    bool moved = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const uint32_t before = epoch_.current();
        ++externalGen_;
        externalMedia_.reset();
        const DomainEffects effects =
            domain_.cmdUnregisterExternalPeer(GAMESTREAM_ATTACHMENT_ID, EndReason::Stopped).effects;
        applyDomainEffectsLocked(effects);
        moved = (epoch_.current() != before);
    }
    if (moved) { externalEpochMoved_.store(true, std::memory_order_release); }
    if (worker_.joinable()) {
        wake_->notify();
        std::unique_lock<TrackedMutex> lock(mutex_);
        externalStopCv_.wait_for(
            lock, 2s, [this] { return !externalPictureActive_ && !externalSoundActive_; });
    }
    notifyChanged();
}

void ScreenService::setExternalStopCallback(std::function<void()> cb) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    externalStopCallback_ = std::move(cb);
}

void ScreenService::requestExternalKeyframe() noexcept {
    externalPictureSink_.requestKeyframe();
    ports_.picture.orderChanged();
}

void ScreenService::requestExternalRepair(uint32_t refFrame) noexcept {
    externalPictureSink_.requestRepair(refFrame);
    ports_.picture.orderChanged();
}

void ScreenService::setExternalTargetBitrateBps(uint64_t bps) noexcept {
    externalPictureSink_.setTargetBitrateBps(bps);
    ports_.picture.orderChanged();
}

// ---- Protocol v8 Multi-Stream & Governance API ----------------------------------

DomainCreateStreamOutcome ScreenService::createStreamV8(const ScreenCaller& caller, DeviceRole role,
                                                        const CreateStreamRequest& req,
                                                        StreamEntry* outStream, StreamSalt* outSalt,
                                                        ViewerTag* outViewerTag,
                                                        uint16_t* outPort) {
    DomainCreateStreamOutcome outcome;
    const uint64_t grant = sessions_.screenGrantOf(caller.deviceId);
    if (grant == 0U) {
        outcome.error = DomainError::ScreenNotGranted;
        return outcome;
    }
    const bool needsNativeLane =
        (req.transport == StreamTransport::NativeUdp && req.castTarget.empty());
    const auto giveUpAt = Clock::now() + ROOM_WAIT;
    bool written = false;

    const auto attemptCreate = [&]() -> DomainEffects {
        if (needsNativeLane && !hasRoomLocked()) { return {}; }
        written = true;
        const DeviceRef ref = refOfLocked(caller.deviceId);
        Device& dev = devices_[caller.deviceId];
        dev.name = caller.name;
        dev.pairingKey = caller.pairingKey;
        dev.ipv4 = caller.ipv4;

        CreateStreamRequest resolvedReq = req;
        if (!resolvedReq.appId.empty()) {
            promoteLibraryAppLocked(resolvedReq.appId);
            const std::optional<AppRef> appRef = apps_.find(resolvedReq.appId);
            if (!appRef) {
                outcome.error = DomainError::UnknownApp;
                return {};
            }
            resolvedReq.app = appRef;
        }
        if (!resolvedReq.castTarget.empty()) {
            CastRef matched = 0U;
            for (const auto& [cref, cdev] : castKnown_) {
                if (cdev.target == resolvedReq.castTarget) {
                    matched = cref;
                    break;
                }
            }
            if (matched == 0U) {
                outcome.error = DomainError::UnknownTarget;
                return {};
            }
            resolvedReq.castRef = matched;
            resolvedReq.transport = StreamTransport::CastWebRtc;
        }

        const uint32_t freshId = freshStreamIdLocked();
        outcome = domain_.cmdCreateStream(ref, caller.deviceId, caller.name, role, resolvedReq,
                                          freshId, nowUs());
        if (outcome.error == DomainError::None) { dev.grant = grant; }
        return outcome.effects;
    };

    change(attemptCreate);
    while (!written) {
        if (Clock::now() >= giveUpAt) {
            outcome.error = DomainError::StreamLimitReached;
            return outcome;
        }
        std::this_thread::sleep_for(ROOM_LOOK_EVERY);
        change(attemptCreate);
    }

    if (!sessions_.holdsScreenGrant(caller.deviceId)) {
        const bool sentToTv =
            (req.transport == StreamTransport::CastWebRtc || !req.castTarget.empty());
        onSessionsEnded({{caller.deviceId, grant}},
                        sentToTv ? SessionEnding::Kicked : SessionEnding::Closed);
        outcome.error = DomainError::ScreenNotGranted;
        return outcome;
    }

    if (outcome.error == DomainError::None) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (const StreamEntry* entry = domain_.findStream(outcome.streamId)) {
            if (outStream != nullptr) { *outStream = *entry; }
        }
        if (const auto sit = streams_.find(outcome.streamId); sit != streams_.end()) {
            if (outSalt != nullptr) { *outSalt = sit->second.salt; }
            if (outViewerTag != nullptr) { *outViewerTag = sit->second.viewerTag; }
            if (outPort != nullptr) { *outPort = lanes_.port(); }
        }
    }
    return outcome;
}

DomainPatchStreamOutcome ScreenService::patchStreamV8(const std::string& callerDeviceId,
                                                      DeviceRole role, uint32_t streamId,
                                                      const PatchStreamRequest& patch,
                                                      StreamEntry* outStream, StreamSalt* outSalt,
                                                      ViewerTag* outViewerTag, uint16_t* outPort) {
    DomainPatchStreamOutcome outcome;
    change([&]() -> DomainEffects {
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef = devIt != devices_.end() ? devIt->second.ref : 0U;
        outcome = domain_.cmdPatchStream(callerRef, role, streamId, patch, freshStreamIdLocked(),
                                         nowUs());
        if (outcome.error == DomainError::None && patch.sessionMode.has_value() &&
            sessionModeOverride_ != patch.sessionMode) {
            sessionModeOverride_ = patch.sessionMode;
            epoch_.move();
        }
        return outcome.effects;
    });
    if (outcome.error == DomainError::None) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (const StreamEntry* entry = domain_.findStream(outcome.streamId)) {
            if (outStream != nullptr) { *outStream = *entry; }
        }
        if (const auto sit = streams_.find(outcome.streamId); sit != streams_.end()) {
            if (outSalt != nullptr) { *outSalt = sit->second.salt; }
            if (outViewerTag != nullptr) { *outViewerTag = sit->second.viewerTag; }
            if (outPort != nullptr) { *outPort = lanes_.port(); }
        }
    }
    return outcome;
}

DomainDeleteStreamOutcome ScreenService::deleteStreamV8(const std::string& callerDeviceId,
                                                        DeviceRole role, uint32_t streamId,
                                                        bool stopApp) {
    DomainDeleteStreamOutcome outcome;
    change([&]() -> DomainEffects {
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef =
            callerDeviceId.empty() ? 0U : (devIt != devices_.end() ? devIt->second.ref : 0U);
        outcome = domain_.cmdDeleteStream(callerRef, role, streamId, stopApp, nowUs());
        return outcome.effects;
    });
    return outcome;
}

DomainError ScreenService::setStreamInputPolicy(const std::string& callerDeviceId, DeviceRole role,
                                                uint32_t streamId, InputControlMode mode) {
    DomainError err = DomainError::None;
    change([&]() -> DomainEffects {
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef =
            callerDeviceId.empty() ? 0U : (devIt != devices_.end() ? devIt->second.ref : 0U);
        DomainEffects effects;
        err = domain_.cmdSetInputPolicy(callerRef, role, streamId, mode, effects);
        return effects;
    });
    return err;
}

DomainError ScreenService::setPanicMuteGuests(DeviceRole role, bool muted) {
    DomainError err = DomainError::None;
    change([&]() -> DomainEffects {
        DomainEffects effects;
        err = domain_.cmdSetPanicMute(role, muted, effects);
        return effects;
    });
    return err;
}

DomainMultiStreamView ScreenService::streamsRoster(const std::string& callerDeviceId,
                                                   DeviceRole role) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    const auto devIt = devices_.find(callerDeviceId);
    const DeviceRef callerRef = devIt != devices_.end() ? devIt->second.ref : 0U;
    DomainMultiStreamView out = projectStreamsRoster(domain_, callerRef, role);
    enrichMultiStreamViewLocked(out);
    return out;
}

StreamRegistrySnapshot ScreenService::registrySnapshot(const std::string& callerDeviceId,
                                                       DeviceRole role) {
    return streamsRoster(callerDeviceId, role).snapshot;
}

StreamRegistrySnapshot ScreenService::adminRegistrySnapshot() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return projectAdminOverview(domain_).snapshot;
}

void ScreenService::setSessionModeFromClient(SessionModeKind mode) {
    uint8_t code = 1U;
    if (mode == SessionModeKind::Game) {
        code = 2U;
    } else if (mode == SessionModeKind::Desktop) {
        code = 3U;
    }
    clientSessionModeRequested_.store(code, std::memory_order_release);
    wake_->notify();
}

// ---- what the Cast port tells --------------------------------------------------------

void ScreenService::endCast(const CastEnding& ending) {
    bool isThere = false;
    change([&]() -> DomainEffects {
        isThere = ending.play == castPlay_;
        if (!isThere) { return {}; }
        castOverlay_ = cast::StreamOverlayMode::Off;
        castFailure_ = {castKnown_[ending.device].name, ending.reason, ending.trouble, ending.why};
        castFailedAt_ = Clock::now();
        return domain_.onCastFailed(ending.device, ending.reason);
    });
    if (!isThere) { return; }
    const bool isProof = ending.trouble == cast::CastTrouble::NotProven;
    note(ending.reason == EndReason::Stopped ? LogLevel::INFO : LogLevel::WARN,
         (isProof ? "The Cast device did not prove that it is one: "
                  : "The picture on the Cast device ended: ") +
             ending.why);
}

// ---- the worker ------------------------------------------------------------------------

void ScreenService::run() {
    while (true) {
        const bool stopping = stopping_.load(std::memory_order_seq_cst);
        const bool needSupport = supportChanged_.exchange(false, std::memory_order_seq_cst);
        const bool needConfig = configChanged_.exchange(false, std::memory_order_seq_cst);
        if (needSupport || needConfig) { refreshSupport(); }
        if (appsChanged_.exchange(false, std::memory_order_seq_cst)) { refreshApps(); }
        tickBlankConfirm();
        pictureSupervisor_.get().convergeRestoreDisplays(*this);
        if (const uint8_t reqMode =
                clientSessionModeRequested_.exchange(0U, std::memory_order_acq_rel);
            reqMode != 0U) {
            const SessionModeKind nextMode =
                reqMode == 2U ? SessionModeKind::Game
                              : (reqMode == 3U ? SessionModeKind::Desktop : SessionModeKind::Auto);
            bool moved = false;
            {
                const std::lock_guard<TrackedMutex> lock(mutex_);
                if (sessionModeOverride_ != nextMode) {
                    sessionModeOverride_ = nextMode;
                    epoch_.move();
                    moved = true;
                }
            }
            if (moved) {
                sessions_.notifyScreenEpochMoved();
                notifyChanged();
            }
        }
        if (externalEpochMoved_.exchange(false, std::memory_order_acq_rel)) {
            sessions_.notifyScreenEpochMoved();
        }
        if (stopExternalRequested_.exchange(false, std::memory_order_acq_rel)) {
            std::function<void()> stopExt;
            {
                const std::lock_guard<TrackedMutex> lock(mutex_);
                stopExt = externalStopCallback_;
            }
            if (stopExt) {
                stopExt();
            } else {
                stopExternalMedia();
            }
        }
        change([this] { return domain_.onTick(nowUs()); });
        runJobs();
        castSupervisor_.get().convergeMedia(*this);
        pictureSupervisor_.get().convergeVirtualAcquires(*this);
        pictureSupervisor_.get().convergePicture(*this);
        pictureSupervisor_.get().convergeVirtualReleases(*this);
        audioSupervisor_.get().converge(*this);
        pictureSupervisor_.get().convergeKeepAwake(*this);
        castSupervisor_.get().convergeDiscovery(*this);
        watch();
        collectClosed();
        tellDestinations();
        convergeLanes();
        answerConsent();
        answerCheck();
        if (stopping && !lanes_.running()) {
            pictureSupervisor_.get().detachMultiPictures(*this);
            encodePool_.get().shutdownAll();
            pictureSupervisor_.get().convergeVirtualReleases(*this);
            audioSupervisor_.get().detach(*this);
            return;
        }
        wake_->wait(nextLook());
    }
}

std::optional<ScreenService::Clock::time_point> ScreenService::nextLook() {
    const auto now = Clock::now();
    std::optional<Clock::time_point> next;
    const auto by = [&next](Clock::time_point at) { next = next ? std::min(*next, at) : at; };
    if (lanes_.retiredCount() != 0U) { by(now + RECLAIM_AGAIN_AFTER); }
    if (bindAgainAt_) { by(*bindAgainAt_); }
    if (stopBy_) { by(*stopBy_); }
    if (const auto dtlsDue = castSupervisor_.get().nextDtlsTimeout()) { by(*dtlsDue); }
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (blankConfirm_.pending()) {
        const int64_t remain = blankConfirm_.remainingMs(steadyNowMs());
        by(now + std::chrono::milliseconds(std::max<int64_t>(remain, 1)));
    }
    if (lanes_.liveCount() != 0U || lanes_.hasCast() || !streams_.empty() ||
        externalMedia_.has_value()) {
        by(now + LOOK_EVERY);
    }
    if (const std::optional<uint64_t> due = domain_.nextDueUs()) {
        by(startedAt_ + std::chrono::microseconds(*due));
    }
    return next;
}

ScreenService::HostSupport ScreenService::refreshSupport() {
    PictureSupport picture = onPort([this] { return ports_.picture.support(); });
    const SoundSupport sound = onPort([this] { return ports_.sound.support(); });
    VirtualDisplayDriverInfo probedDriver = onPort([this] {
        if (ports_.virtualDisplayPool != nullptr) {
            return ports_.virtualDisplayPool->probeDriver();
        }
        return vdisplayPort().probeDriver();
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
        // B-3: separate maximum negotiable surround capability from active endpoint
        // capturedChannels!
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
        const bool pictureChanged =
            pictureReason_.load(std::memory_order_seq_cst) != picture.reason;
        const bool soundChanged = soundReason_.load(std::memory_order_seq_cst) != sound.reason;
        if (pictureChanged) {
            pictureFailure_.store(PictureReason::None, std::memory_order_seq_cst);
        }
        if (soundChanged) { soundFailure_.store(SoundReason::None, std::memory_order_seq_cst); }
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
        recomputeStrategyDecisionsLocked(displayDecision_, soundDecision_);
        captureStrategy_ = (picture.captureStrategy == CaptureStrategy::Virtual ||
                            isVirtualDisplayStrategy(displayDecision_.active))
                               ? CaptureStrategy::Virtual
                               : CaptureStrategy::Mirror;
        if (!ready) {
            syncDomainCapabilitiesLocked();
            domain_.syncPhysicalDisplays(displays_);
            return {};
        }
        hostScreen_ = effectiveHostScreenForLocked(displayDecision_.active);
        syncDomainCapabilitiesLocked();
        domain_.syncPhysicalDisplays(displays_);
        const HostScreen physHost = effectiveHostScreenForLocked(DisplayStrategy::PhysicalMirror);
        const DisplayStrategy virtStrat = virtualDisplayDriver_.inDriverEncode
                                              ? DisplayStrategy::VirtualDriverEncode
                                              : DisplayStrategy::VirtualCapture;
        const HostScreen virtHost = effectiveHostScreenForLocked(virtStrat);
        return domain_.onHostScreenChanged(physHost, virtHost, freshStreamIdLocked());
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
    const bool hasDesktop = std::any_of(fullLib.begin(), fullLib.end(),
                                        [](const FoundApp& a) { return a.id == DESKTOP_APP_ID; });
    if (!hasDesktop) {
        FoundApp desktop;
        desktop.id = std::string(DESKTOP_APP_ID);
        desktop.kind = std::string(DESKTOP_APP_ID);
        desktop.name = "Desktop";
        desktop.running = true;
        desktop.source = "system";
        desktop.category = "desktop";
        desktop.closable = false;
        desktop.sessionModeHint = "desktop";
        desktop.sortTitle = "desktop";
        fullLib.insert(fullLib.begin(), std::move(desktop));
    }
    const OnGameExit settingsOnGameExit =
        settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
    size_t leftOut = 0U;
    change([&] {
        libraryApps_ = fullLib;
        if (!pinnedAppId_.empty()) {
            const bool inFound = std::any_of(found.begin(), found.end(), [&](const FoundApp& a) {
                return a.id == pinnedAppId_;
            });
            if (!inFound) {
                const auto libIt =
                    std::find_if(libraryApps_.begin(), libraryApps_.end(),
                                 [&](const FoundApp& a) { return a.id == pinnedAppId_; });
                if (libIt != libraryApps_.end()) { found.insert(found.begin(), *libIt); }
            }
        }
        domain_.setOnGameExit(onGameExitOverride_.value_or(settingsOnGameExit));
        if (waits_.launcherHandoffGrace.count() > 0) {
            domain_.setExitGraceUs(static_cast<uint64_t>(waits_.launcherHandoffGrace.count()));
        }
        leftOut = apps_.update(found, [this](AppRef app) { return domain_.namesApp(app); });
        std::optional<AppRef> launcher;
        for (const AppRef ref : apps_.shown()) {
            const FoundApp& entry = apps_.entry(ref);
            if (entry.kind == "steamBigPicture" || entry.kind == "playnite") {
                launcher = ref;
                break;
            }
        }
        domain_.setLauncherApp(launcher);
        return domain_.onAppsUpdated(apps_.presences(), apps_.revision());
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

bool ScreenService::leaveLanes(bool forAnotherPort) {
    if (!stopBy_) {
        if (forAnotherPort) {
            change([this] { return domain_.cmdStopEverywhere(EndReason::Stopped); });
        }
        stopBy_ = Clock::now() + LAST_WORDS;
    }
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanesUp_ = false;
        if (lanes_.liveCount() != 0U && Clock::now() < *stopBy_) { return false; }
    }
    pictureSupervisor_.get().detachPicture(*this);
    pictureSupervisor_.get().detachMultiPictures(*this);
    audioSupervisor_.get().detach(*this);
    castSupervisor_.get().dropActiveMedia(*this, true);
    lanes_.stop();
    toldDestinations_.clear();
    const std::lock_guard<TrackedMutex> lock(mutex_);
    lanes_.clear();
    stopBy_.reset();
    return true;
}

void ScreenService::convergeLanes() {
    const bool wanted = !stopping_.load(std::memory_order_seq_cst) && settings_.allowed() &&
                        pictureReason_.load(std::memory_order_seq_cst) == PictureReason::None;
    const uint16_t port = settings_.port();
    const bool moves = port != portAsked_;
    if (lanes_.running() && (!wanted || moves) && !leaveLanes(wanted)) { return; }
    if (!wanted) {
        bindAgainAt_.reset();
        portTaken_.store(false, std::memory_order_seq_cst);
        return;
    }
    stopBy_.reset();
    if (lanes_.running()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanesUp_ = true;
        return;
    }
    if (!moves && bindAgainAt_ && Clock::now() < *bindAgainAt_) { return; }
    std::string error;
    portAsked_ = port;
    if (lanes_.start(port, error)) {
        bindAgainAt_.reset();
        lastTurnAt_ = Clock::now();
        note(LogLevel::INFO, "Listening on UDP port " + std::to_string(lanes_.port()));
        const std::lock_guard<TrackedMutex> lock(mutex_);
        lanesUp_ = true;
    } else {
        bindAgainAt_ = Clock::now() + waits_.udpPortFrees;
        if (moves || !portTaken_.load(std::memory_order_seq_cst)) {
            note(LogLevel::ERR,
                 "UDP port " + std::to_string(port) + " cannot be opened for the screen: " + error);
        }
    }
    const bool taken = !lanes_.running();
    if (portTaken_.exchange(taken, std::memory_order_seq_cst) != taken) {
        sessions_.notifyScreenPolicyChanged();
    }
}

void ScreenService::collectClosed() {
    std::vector<ScreenLanes::Closed> closed;
    std::vector<ScreenLanes::Closed> unasked;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        closed = lanes_.closed();
        for (const ScreenLanes::Closed& lane : closed) {
            if (streams_.contains(lane.streamId)) { unasked.push_back(lane); }
        }
    }
    for (const ScreenLanes::Closed& lane : unasked) {
        change([&] {
            streams_.erase(lane.streamId);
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
            lanes_.forget(lane.streamId);
        }
    }
    lanes_.reclaim();
}

void ScreenService::tellDestinations() {
    std::vector<MediaAddress> to;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        to = lanes_.destinations();
    }
    if (to == toldDestinations_) { return; }
    onPort([&] { ports_.socket.setDestinations(to); });
    toldDestinations_ = std::move(to);
}

// ---- nothing freezes silently ------------------------------------------------------------

void ScreenService::failPicture(PictureReason reason, const std::string& detail) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    pictureFailure_.store(reason, std::memory_order_seq_cst);
    unavailable_ = detail;
}

void ScreenService::pictureWorks() {
    const PictureReason before =
        pictureFailure_.exchange(PictureReason::None, std::memory_order_seq_cst);
    if (before == PictureReason::None) { return; }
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
    watchSender();
    pictureSupervisor_.get().watchPicture(*this);
    audioSupervisor_.get().watch(*this);
    std::vector<uint32_t> homeless;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        for (const auto& [id, stream] : streams_) {
            (void)stream;
            if (lanes_.find(id) == nullptr) { homeless.push_back(id); }
        }
    }
    for (const uint32_t id : homeless) {
        failStream(id, EndReason::EncoderFailed, "there was no room for it");
    }
}

void ScreenService::watchSender() {
    const auto now = Clock::now();
    const uint64_t turns = lanes_.senderTurns();
    std::vector<uint32_t> streams;
    size_t live = 0U;
    bool hasCast = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        live = lanes_.liveCount();
        hasCast = lanes_.hasCast();
        for (const auto& [id, stream] : streams_) {
            (void)stream;
            streams.push_back(id);
        }
    }
    if (turns != lastTurns_ || (live == 0U && !hasCast)) {
        lastTurns_ = turns;
        lastTurnAt_ = now;
        if (senderStuck_.exchange(false, std::memory_order_seq_cst)) {
            sessions_.notifyScreenPolicyChanged();
        }
        return;
    }
    if (now - lastTurnAt_ < SENDER_STUCK_AFTER) { return; }
    if (senderStuck_.exchange(true, std::memory_order_seq_cst)) { return; }
    for (const uint32_t id : streams) {
        failStream(id, EndReason::EncoderFailed, "the send thread stopped turning");
    }
    if (hasCast) { failCast(EndReason::EncoderFailed, "the send thread stopped turning"); }
    sessions_.notifyScreenPolicyChanged();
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

void ScreenService::answerCheck() {
    std::shared_ptr<std::promise<ScreenCheck>> asked;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        asked = check_;
    }
    if (!asked) { return; }
    const ScreenCheck answer = selfCheckRunner_.get().runCheck(*this);
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        check_.reset();
    }
    asked->set_value(answer);
}

// ---- Narrow supervisor host implementations (0 friend classes, 0 new locks) ----

void ScreenService::runOnPort(const std::function<void()>& fn) {
    onPort(fn);
}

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
            if (CastLane* cast = lanes_.cast()) {
                AudioRouteMode castRoute = AudioRouteMode::WithStream;
                if (const StreamEntry* cs = domain_.findCastStream(activeCast->device)) {
                    castRoute = cs->audioRoute;
                }
                if (castRoute == AudioRouteMode::Both) { snap.anyRouteBoth = true; }
                snap.wanted.emplace(
                    CAST_ATTACHMENT_ID,
                    WantedAudioRuntime{2U, activeCast->audioPtimeMs, activeCast->audioInbandFec,
                                       false, 0U, castRoute, AudioSourceKind::SystemDefault, 0U,
                                       &cast->sound});
            }
        }
        for (const auto& [id, stream] : streams_) {
            ScreenLane* lane = lanes_.find(id);
            if (stream.params.audioChannels == 0U || lane == nullptr) { continue; }
            AudioRouteMode route = AudioRouteMode::WithStream;
            AudioSourceKind source = AudioSourceKind::SystemDefault;
            uint32_t targetPid = 0U;
            std::optional<SoundStrategy> entryStrategy;
            if (const StreamEntry* entry = domain_.findStream(id)) {
                route = entry->audioRoute;
                source = entry->audioSource;
                targetPid = entry->audioTargetPid;
                if (entry->soundStrategy != SoundStrategy::Auto) {
                    entryStrategy = entry->soundStrategy;
                }
                if (route == AudioRouteMode::Off || route == AudioRouteMode::PcOnly) { continue; }
            }
            if (route == AudioRouteMode::Both) { snap.anyRouteBoth = true; }
            if ((source == AudioSourceKind::ProcessTree ||
                 source == AudioSourceKind::SystemExclude) &&
                targetPid != 0U && snap.wantedTargetPid == 0U) {
                snap.wantedSource = source;
                snap.wantedTargetPid = targetPid;
            }
            snap.wanted.emplace(id,
                                WantedAudioRuntime{stream.params.audioChannels, 5U, false, false,
                                                   0U, route, source, targetPid, &lane->sound});
            if (!wantedSoundPref) {
                if (stream.quickSettings.soundStrategy) {
                    wantedSoundPref = stream.quickSettings.soundStrategy;
                } else if (entryStrategy) {
                    wantedSoundPref = entryStrategy;
                }
            }
        }
        if (externalMedia_ && externalMedia_->req.audioChannels > 0U &&
            externalMedia_->sink != nullptr) {
            snap.wanted.emplace(
                GAMESTREAM_ATTACHMENT_ID,
                WantedAudioRuntime{externalMedia_->req.audioChannels, 5U, false, true, externalGen_,
                                   AudioRouteMode::WithStream, AudioSourceKind::SystemDefault, 0U,
                                   nullptr});
        }
        if (!snap.anyRouteBoth && wantedSoundPref) {
            snap.effectiveStrategy = effectiveSoundStrategyForLocked(wantedSoundPref);
        }
    }
    return snap;
}

bool ScreenService::tryActivateExternalAudio(uint64_t externalGen, uint8_t channels) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (!externalMedia_ || externalGen_ != externalGen || externalMedia_->sink == nullptr) {
        return false;
    }
    externalSoundSink_.reset(externalMedia_->sink, channels);
    externalSoundActive_ = true;
    externalSoundGen_ = externalGen;
    return true;
}

void ScreenService::onExternalAudioDetached() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        externalSoundActive_ = false;
        externalSoundGen_ = 0U;
    }
    externalStopCv_.notify_all();
}

void ScreenService::updateAudioRuntimeState(uint8_t capturedChannels, bool audioRecovering,
                                            bool soundStrategyLocked) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    domain_.capabilitiesMut().capturedAudioChannels = capturedChannels;
    domain_.capabilitiesMut().audioRecovering = audioRecovering;
    domain_.capabilitiesMut().soundStrategyLocked = soundStrategyLocked;
}

bool ScreenService::ensureLanesRunning() {
    if (!lanes_.running()) { convergeLanes(); }
    return lanes_.running();
}

HostScreen ScreenService::currentHostScreen() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return hostScreen_;
}

void ScreenService::openCastLane(const CastLaneSetup& setup) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    lanes_.openCast(setup);
}

void ScreenService::dropCastLane() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    lanes_.dropCast();
}

bool ScreenService::installCastSrtpKeys(uint64_t laneId, const SrtpKeyMaterial& keys) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return lanes_.installCastSrtpKeys(laneId, keys);
}

void ScreenService::setCastLaneSound(bool sound) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    lanes_.setCastSound(sound);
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
    std::optional<CastRef> out = pendingCastStop_;
    pendingCastStop_.reset();
    return out;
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
            if (picture && lanes_.hasCast() && updateMetrics) {
                const cast::StreamFigures& f = picture->figures;
                const auto decodeUs =
                    static_cast<uint32_t>(std::max(0.0, f.decodeMs.value_or(0.0)) * 1000.0);
                const auto bufferUs =
                    static_cast<uint32_t>(std::max(0.0, f.bufferMs.value_or(0.0)) * 1000.0);
                const auto fpsMilli =
                    static_cast<uint32_t>(std::max(0.0, f.framesPerSecond.value_or(0.0)) * 1000.0);
                const uint64_t dropped = f.framesDropped.value_or(0U);
                lanes_.updateCastMetrics(decodeUs, bufferUs, fpsMilli, dropped);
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
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blankConfirm_.cancel();
        physicalMonitorsBlanked_ = physicalBlanked;
        domain_.onPhysicalMonitorsBlankedChanged(physicalMonitorsBlanked_);
        ++restoreDisplaysDoneGen_;
    }
    restoreDisplaysCv_.notify_all();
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
    snap.hasExternalMedia = externalMedia_.has_value();
    snap.externalPictureGen = externalPictureGen_;

    for (const auto& [id, stream] : streams_) {
        if (!stream.params.video || lanes_.find(id) == nullptr) { continue; }
        WantedVideoRuntime w;
        w.streamId = id;
        w.params = stream.params;
        w.video = *stream.params.video;
        w.quickSettings = stream.quickSettings;
        w.hdrMode = (snap.configuredHdrMode != HdrMode::Sdr && stream.quickSettings.hdr)
                        ? *stream.quickSettings.hdr
                        : snap.configuredHdrMode;
        w.effectiveDisplayStrategy =
            stream.quickSettings.displayStrategy
                ? effectiveDisplayStrategyForLocked(stream.quickSettings.displayStrategy)
                : snap.configuredDisplayStrategy;
        w.matchClientMode = snap.configuredMatchClientMode;
        w.refreshMultiplier = snap.configuredRefreshMultiplier;
        if (const std::string* devId = idOfLocked(stream.device)) { w.viewerDeviceId = *devId; }
        if (const StreamEntry* entry = domain_.findStream(id)) {
            w.displaySourceId = entry->displaySourceId;
            w.displayKind = entry->displayKind;
            w.viewer = entry->baseViewer;
            w.allocatingDisplay = (entry->state == StreamLifecycleState::AllocatingDisplay);
            if (const DisplaySourceState* disp = domain_.findDisplay(entry->displaySourceId)) {
                w.virtualLeaseId = disp->virtualLeaseId;
                w.nonPrimaryAttach = (disp->kind == DisplaySourceKind::Physical && !disp->primary &&
                                      entry->displaySourceId != "primary");
            }
        }
        if (w.displaySourceId.empty()) { w.displaySourceId = "primary"; }
        snap.wantedMulti.emplace(id, w);
    }

    if (snap.castReady && !snap.wantedMulti.empty()) {
        WantedVideoRuntime cw;
        cw.streamId = CAST_ATTACHMENT_ID;
        cw.isCast = true;
        cw.video = activeCast->video;
        cw.hdrMode = HdrMode::Sdr;
        if (const StreamEntry* cs = domain_.findCastStream(activeCast->device)) {
            cw.displaySourceId = cs->displaySourceId;
            cw.displayKind = cs->displayKind;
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
        cw.effectiveDisplayStrategy = snap.configuredDisplayStrategy;
        cw.matchClientMode = snap.configuredMatchClientMode;
        cw.refreshMultiplier = snap.configuredRefreshMultiplier;
        cw.hdrMode = snap.configuredHdrMode;
        snap.wantedCastSingle = std::move(cw);
    }
    if (externalMedia_ && !snap.stopping && snap.pictureHealthy) {
        WantedVideoRuntime ext;
        ext.streamId = GAMESTREAM_ATTACHMENT_ID;
        ext.isExternal = true;
        ext.video = externalMedia_->req.video;
        ext.effectiveDisplayStrategy = externalMedia_->req.displayStrategy;
        ext.matchClientMode = externalMedia_->req.matchClientMode;
        ext.refreshMultiplier = externalMedia_->req.refreshMultiplier;
        ext.hdrMode = externalMedia_->req.hdrMode;
        ext.externalBitrateBps = externalMedia_->req.initialBitrateBps;
        ext.externalSlot = externalMedia_->req.clientIdentitySlot;
        ext.externalGen = externalGen_;
        snap.wantedExternalSingle = std::move(ext);
    }
    return snap;
}

bool ScreenService::hasAnyCastStream() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return domain_.findAnyCastStream() != nullptr;
}

PictureLink* ScreenService::bindLanePicture(uint32_t streamId, bool isCast,
                                            IPicturePort& orderPort, const SendLimits& limits,
                                            ScreenLane** outCursorLane) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    PictureLink* const link = isCast ? lanes_.setCastPicture(orderPort, limits)
                                     : lanes_.setPicture(streamId, orderPort, limits);
    if (outCursorLane != nullptr) { *outCursorLane = isCast ? nullptr : lanes_.find(streamId); }
    return link;
}

void ScreenService::clearLanePicture(uint32_t streamId, bool isCast) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (isCast) {
        lanes_.clearCastPicture();
    } else {
        lanes_.clearPicture(streamId);
    }
}

ScreenLane* ScreenService::findNativeLane(uint32_t streamId) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return lanes_.find(streamId);
}

bool ScreenService::tryActivateExternalPicture(uint64_t externalGen, bool inPlaceReconfigure,
                                               uint64_t bitrateBps, uint32_t fps,
                                               uint32_t maxFrameBytes) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    if (!externalMedia_ || externalGen_ != externalGen || externalMedia_->sink == nullptr) {
        return false;
    }
    if (inPlaceReconfigure) {
        externalPictureSink_.reconfigure(bitrateBps, fps, maxFrameBytes);
    } else {
        externalPictureSink_.reset(externalMedia_->sink, bitrateBps, fps, maxFrameBytes);
        externalPictureActive_ = true;
        externalPictureGen_ = externalGen;
    }
    return true;
}

void ScreenService::onExternalPictureDetached() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        externalPictureActive_ = false;
        externalPictureGen_ = 0U;
    }
    externalStopCv_.notify_all();
}

void ScreenService::recordActiveDisplayStrategy(DisplayStrategy activeStrategy,
                                                std::optional<DisplayStrategyPreference> viewerPref,
                                                bool physicalBlanked) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    const bool isPerViewerPhysicalOverride =
        (viewerPref == DisplayStrategyPreference::Physical &&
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
        if (const CastLane* lane = lanes_.cast()) {
            out.frames =
                static_cast<uint32_t>(lane->status.framesSent.load(std::memory_order_relaxed));
            out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
        }
    } else if (const ScreenLane* lane = lanes_.find(streamId)) {
        out.frames = static_cast<uint32_t>(lane->status.framesSent.load(std::memory_order_relaxed));
        out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
    }
    return out;
}

bool ScreenService::ensureLanesRunningForCheck() {
    bindAgainAt_.reset();
    convergeLanes();
    return lanes_.running();
}

} // namespace satellite::screen
