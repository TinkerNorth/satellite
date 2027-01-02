// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_service.h"

#include "app/screen_projection_builder.h"
#include "core/screen/cast_target_enricher.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/session_service.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {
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
      epoch_(epoch), log_(log), crypto_(crypto != nullptr ? *crypto : defaultScreenCryptoPort()),
      wake_(std::make_shared<satellite::TimedWake>()), castMediaBridge_(std::move(castMedia)),
      domain_(epoch, static_cast<uint64_t>(waits.appCloses.count())), catalog_(ports.apps),
      blanking_(waits.blankConfirmTimeout.count()),
      laneCoord_(ports.socket, parityKernel,
                 {[](void* wake) noexcept { static_cast<satellite::TimedWake*>(wake)->notify(); },
                  wake_.get()},
                 crypto_, waits.silence, waits.udpPortFrees, log),
      poolWakePort_(orderWakeHub_),
      encodePool_(std::in_place, ports_.encodePoolFactories, &orderWakeHub_) {
    if (castMediaBridge_) { castMediaBridge_->attachWake(wake_); }
}

ScreenService::~ScreenService() {
    joinWorker();
    if (castMediaBridge_) { castMediaBridge_->attachWake(nullptr); }
    for (auto& [id, device] : devices_) {
        (void)id;
        crypto_.secureZero(device.laneInfo.pairingKey.data(), device.laneInfo.pairingKey.size());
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

CapabilityResolverInputs ScreenService::capabilityInputsLocked() const {
    CapabilityResolverInputs in;
    in.platform = currentHostPlatform();
    in.windowsBuild = in.platform == HostPlatform::Windows ? WIN11_24H2_BUILD : 0U;
    in.pictureReason = pictureReason_.load(std::memory_order_seq_cst);
    in.soundReason = soundReason_.load(std::memory_order_seq_cst);
    in.soundFailure = soundFailure_.load(std::memory_order_seq_cst);
    in.rawHostScreen = rawHostScreen_;
    in.hostScreen = hostScreen_;
    in.physicalScreenWidth = physicalScreenWidth_;
    in.physicalScreenHeight = physicalScreenHeight_;
    in.physicalScreenRefreshHz = physicalScreenRefreshHz_;
    in.encoderName = encoderName_;
    in.softwareEncoder = softwareEncoder_;
    in.virtualDisplayDriver = virtualDisplayDriver_;
    in.hasVirtualDisplayPool = ports_.virtualDisplayPool != nullptr;
    if (ports_.virtualDisplayPool != nullptr) {
        in.poolMaxVirtualDisplays = ports_.virtualDisplayPool->maxDisplays();
    }
    in.displays = displays_;
    in.hdr10Supported = hdr10Supported_;
    in.blankPhysicalSupported = blankPhysicalSupported_;
    in.physicalMonitorsBlanked = domain_.read().capabilities().physicalMonitorsBlanked;
    in.soundVirtualSinkSupported = soundVirtualSinkSupported_;
    in.soundVirtualSinkAvailable = soundVirtualSinkAvailable_;
    in.soundMuteBreaksLoopback = soundMuteBreaksLoopback_;
    in.soundPeriodMs = soundPeriodMs_;
    in.configuredDisplayStrategy = configuredDisplayStrategy();
    in.configuredMatchClientMode = configuredMatchClientMode();
    in.configuredRefreshMultiplier = configuredRefreshMultiplier();
    in.configuredBlankPhysicalMonitors = configuredBlankPhysicalMonitors();
    in.configuredHdrMode = configuredHdrMode();
    in.configuredSoundStrategy = configuredSoundStrategy();
    return in;
}

// ---- Lifecycle ----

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
    worker_ = std::thread([this] {
        const ScopedThreadRole role(ThreadRole::ScreenWorker);
        run();
    });
}

void ScreenService::stop() {
    if (!worker_.joinable()) { return; }
    stopExternalMedia();
    change([](ScreenDomain& dom) { return dom.cmdStopEverywhere(EndReason::Shutdown); });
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
    return {laneCoord_.portTaken(), aCallHangs() || laneCoord_.senderStuck()};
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
    const std::lock_guard<TrackedMutex> lock(mutex_);
    const CapabilityResolverInputs in = capabilityInputsLocked();
    DisplayStrategyDecision d{};
    SoundStrategyDecision s{};
    recomputeStrategyDecisions(in, d, s);
    return buildHostMediaCapabilities(in, d, s);
}

bool ScreenService::change(const std::function<DomainEffects(ScreenDomain&)>& make,
                           ChangeNotify notify) {
    bool moved = false;
    bool work = false;
    std::vector<PendingSessionPolicySync> policySyncs;
    std::function<void()> onChange;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        const uint32_t before = epoch_.current();
        const DomainEffects effects = domain_.mutateLocked(make);
        applyDomainEffectsLocked(effects);
        bool stopExt = false;
        for (const DomainEffect& eff : effects) {
            if (eff.kind == DomainEffectKind::SyncSessionInputPolicies) {
                collectSessionPolicySyncsLocked(policySyncs);
            } else if (eff.kind == DomainEffectKind::NotifyExternalStop) {
                stopExt = true;
            }
        }
        moved = epoch_.current() != before;
        if (stopExt && notify == ChangeNotify::Immediate) { external_.requestStopFromDomain(); }
        if (moved && notify == ChangeNotify::DeferEpochToWorker) { external_.markEpochMoved(); }
        work = moved || !effects.empty() || stopExt;
        if (moved) { onChange = changeCallback_; }
    }
    if (!policySyncs.empty() && notify == ChangeNotify::Immediate) {
        syncSessionPoliciesUnlocked(policySyncs);
    }
    if (work) { wake_->notify(); }
    if (moved) {
        if (notify == ChangeNotify::Immediate) { sessions_.notifyScreenEpochMoved(); }
        if (onChange) { onChange(); }
    }
    return moved;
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

bool ScreenService::waitForLaneRoomAndCommit(
    bool needsRoom, const std::function<DomainEffects(ScreenDomain&, bool&)>& fn) {
    const auto giveUpAt = Clock::now() + ROOM_WAIT;
    bool written = false;
    const auto attempt = [&](ScreenDomain& dom) -> DomainEffects {
        if (needsRoom && !laneCoord_.hasRoomLocked()) { return {}; }
        written = true;
        return fn(dom, written);
    };
    change(attempt);
    while (!written) {
        if (Clock::now() >= giveUpAt) { return false; }
        std::this_thread::sleep_for(ROOM_LOOK_EVERY);
        change(attempt);
    }
    return true;
}

// ---- Public Client / Admin API ----

ScreenDocument ScreenService::view(const std::string& deviceId, DeviceRole callerRole) {
    const SessionModeKind settingsSessionMode =
        settings_.sessionMode ? settings_.sessionMode() : SessionModeKind::Auto;
    const OnGameExit settingsOnGameExit =
        settings_.onGameExit ? settings_.onGameExit() : OnGameExit::Stop;
    const RefreshMultiplier refreshMult = configuredRefreshMultiplier();
    const HdrMode hdrMode = configuredHdrMode();

    const std::lock_guard<TrackedMutex> lock(mutex_);
    const auto known = devices_.find(deviceId);
    const DeviceRef callerRef = known != devices_.end() ? known->second.ref : 0U;
    const CapabilityResolverInputs capInputs = capabilityInputsLocked();
    return buildScreenDocument(ScreenDocumentContext{
        callerRef, callerRole, domain_.read(), catalog_, laneCoord_, castKnown_, capInputs,
        captureStrategy_, sessionModeOverride_, settingsSessionMode, onGameExitOverride_,
        settingsOnGameExit, refreshMult, hdrMode, Clock::now()});
}

ScreenService::LibraryDocument ScreenService::library() {
    const uint64_t ver = catalog_.catalogVersion();
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return catalog_.buildLibraryDocumentLocked(epoch_.current(), ver);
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
    return catalog_.lookupArt(appId, variant, ifNoneMatch, allowFallback);
}

uint64_t ScreenService::catalogVersion() const { return catalog_.catalogVersion(); }

std::optional<AppArtFile> ScreenService::appArt(const std::string& appId,
                                                std::string_view variant) {
    return catalog_.appArt(appId, variant);
}

ScreenAnswer ScreenService::put(const ScreenCaller& caller, const ScreenRequest& request) {
    const uint64_t grant = sessions_.screenGrantOf(caller.deviceId);
    if (grant == 0U) { return ScreenAnswer::NotGranted; }
    const bool mayMakeStream = request.viewer || request.video == PictureTarget::Self ||
                               request.audio == SoundTarget::Self;
    PutResult result = PutResult::Ok;
    bool soundIsBack = false;
    const bool committed =
        waitForLaneRoomAndCommit(mayMakeStream, [&](ScreenDomain& dom, bool&) -> DomainEffects {
            bool metaMoved = false;
            if (request.sessionMode && sessionModeOverride_ != request.sessionMode) {
                sessionModeOverride_ = request.sessionMode;
                metaMoved = true;
            }
            if (request.onGameExit && onGameExitOverride_ != request.onGameExit) {
                onGameExitOverride_ = request.onGameExit;
                dom.setOnGameExit(*request.onGameExit);
                metaMoved = true;
            }
            if (request.app) { catalog_.promoteLibraryAppLocked(*request.app, dom); }

            const DeviceRef ref = refOfLocked(caller.deviceId);
            Device& device = devices_[caller.deviceId];
            device.name = caller.name;
            device.laneInfo.pairingKey = caller.pairingKey;
            device.laneInfo.ipv4 = caller.ipv4;

            const ScreenPut resolvedPut = resolveLocked(request);
            const uint32_t freshNativeId = laneCoord_.freshStreamIdLocked(dom);
            uint32_t freshCastId = 0U;
            if (request.video == PictureTarget::Cast) {
                freshCastId = laneCoord_.freshStreamIdLocked(dom);
                while (freshCastId == freshNativeId) {
                    freshCastId = laneCoord_.freshStreamIdLocked(dom);
                }
            }
            const std::optional<SoundStrategy> prevSoundStrat =
                [&]() -> std::optional<SoundStrategy> {
                if (const uint32_t prevSid = dom.activeStreamOf(ref); prevSid != 0U) {
                    if (const auto qs = dom.streamQuickSettings(prevSid)) {
                        return qs->soundStrategy;
                    }
                }
                return std::nullopt;
            }();
            const DomainLegacyPutOutcome outcome =
                dom.cmdLegacyPut(ref, caller.deviceId, caller.name, caller.role, resolvedPut,
                                 freshNativeId, nowUs(), freshCastId);
            result = outcome.result;
            if (result == PutResult::Ok) {
                device.grant = grant;
                if (const uint32_t sid = dom.activeStreamOf(ref); sid != 0U) {
                    const QuickSettings activeQs =
                        dom.streamQuickSettings(sid).value_or(QuickSettings{});
                    if (prevSoundStrat != activeQs.soundStrategy) { metaMoved = true; }
                    laneCoord_.setRateTuningLocked(sid, activeQs);
                }
                if (metaMoved) { epoch_.move(); }
                if (outcome.asksForSound &&
                    soundFailure_.exchange(SoundReason::None, std::memory_order_seq_cst) !=
                        SoundReason::None) {
                    soundUnavailable_.clear();
                    dom.setHostSoundAvailable(soundReason_.load(std::memory_order_seq_cst) ==
                                              SoundReason::None);
                    soundIsBack = true;
                }
            }
            return outcome.effects;
        });
    if (!committed) { return ScreenAnswer::NotReady; }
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
    change([&](ScreenDomain& dom) -> DomainEffects {
        const std::optional<AppRef> found = catalog_.findLocked(appId);
        if (found) {
            const FoundApp& entry = catalog_.entryLocked(*found);
            if (*found == DESKTOP_APP || !entry.closable || isAppIdDenylisted(entry.id) ||
                isProcessNameDenylisted(entry.name)) {
                result = DomainCloseResult::NotClosable;
                return {};
            }
        }
        const auto known = devices_.find(deviceId);
        const DeviceRef caller = known != devices_.end() ? known->second.ref : 0U;
        const DomainCloseAppOutcome outcome = dom.cmdCloseApp(caller, role, found, nowUs(), force);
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
        if (const StreamEntry* castStream = domain_.read().findAnyCastStream()) {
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
    if (!settings_.allowed()) { return false; }
    bool ok = false;
    change([&](ScreenDomain& dom) -> DomainEffects {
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
            dom.cmdStartCastAdmin(targetRef, sound, laneCoord_.freshStreamIdLocked(dom), nowUs());
        ok = (outcome.error == DomainError::None);
        return outcome.effects;
    });
    return ok;
}

void ScreenService::stopShowing() {
    change([this](ScreenDomain& dom) {
        DomainEffects effects = dom.cmdStopEverywhere(EndReason::AdminStopped);
        if (external_.hasActiveLocked()) {
            DomainEffect stopExt;
            stopExt.kind = DomainEffectKind::NotifyExternalStop;
            effects.push_back(stopExt);
        }
        return effects;
    });
}

ScreenOverview ScreenService::restorePhysicalDisplays() {
    if (!worker_.joinable()) {
        const auto res =
            PhysicalBlankingCoordinator::runRestoreOffLock(ports_.picture, topologyPort(), {});
        const bool moved = change([&](ScreenDomain& dom) -> DomainEffects {
            blanking_.cancelLocked();
            dom.onPhysicalMonitorsBlankedChanged(res.stillBlanked);
            return {};
        });
        if (!moved) { notifyChanged(); }
        return overview();
    }
    uint64_t targetGen = 0U;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        targetGen = blanking_.nextRestoreGenLocked();
        blanking_.requestRestoreLocked();
    }
    wake_->notify();
    blanking_.waitForRestore(mutex_, targetGen, 5s);
    return overview();
}

void ScreenService::restorePhysicalDisplaysAsync() noexcept {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blanking_.cancelLocked();
        blanking_.requestRestoreLocked();
    }
    wake_->notify();
}

ScreenOverview ScreenService::beginBlankMonitorsConfirmation() {
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        blanking_.beginPendingLocked(steadyNowMs());
    }
    wake_->notify();
    notifyChanged();
    return overview();
}

ScreenOverview ScreenService::confirmBlankMonitors() {
    bool confirmed = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        confirmed = blanking_.confirmLocked(steadyNowMs());
    }
    if (confirmed) { note(LogLevel::INFO, "Physical monitor blanking confirmed"); }
    notifyChanged();
    return overview();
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
    std::vector<ActiveSessionEndpoint> endpoints;
    endpoints.reserve(snap.connections.size());
    for (const SessionService::ConnectionSnapshot& conn : snap.connections) {
        endpoints.push_back({conn.deviceId, conn.deviceName, conn.clientIP});
    }
    const std::vector<PairedDevice> paired =
        settings_.pairedDevices ? settings_.pairedDevices() : std::vector<PairedDevice>{};
    enrichCastDevices(out.found, endpoints, paired);
    return out;
}

size_t ScreenService::streamCount() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return laneCoord_.credentialsLocked().size();
}

bool ScreenService::hasActiveMedia() {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    return domain_.read().hasAnyActiveMedia() || external_.hasActiveLocked();
}

ScreenOverview ScreenService::overview() {
    const bool allowed = settings_.allowed();
    const HostMediaSupport support = mediaSupport();
    const uint16_t portInSettings = settings_.port();
    const auto orFailure = [](const auto& says, const auto& failure) {
        const auto r = says.load(std::memory_order_seq_cst);
        return r != decltype(r){} ? r : failure.load(std::memory_order_seq_cst);
    };
    const LaneTrouble nowTrouble = trouble();
    const std::string physDisplayId = configuredPhysicalDisplayId();

    const std::lock_guard<TrackedMutex> lock(mutex_);
    const CapabilityResolverInputs capInputs = capabilityInputsLocked();
    const int64_t nowMs = steadyNowMs();
    const auto nowTp = Clock::now();
    const std::optional<ScreenOverview::CastFailure> visibleFailure =
        (nowTp - castFailedAt_ < waits_.castFailureStays) ? castFailure_ : std::nullopt;
    return buildScreenOverview(
        ScreenOverviewContext{allowed,
                              support,
                              portInSettings,
                              lineReason(orFailure(pictureReason_, pictureFailure_), nowTrouble),
                              lineReason(orFailure(soundReason_, soundFailure_), nowTrouble),
                              hostScreen_,
                              encoderName_,
                              captureStrategy_,
                              softwareEncoder_,
                              fedoraStockMesa_,
                              canChooseScreen_,
                              unavailable_,
                              soundUnavailable_,
                              soundOutput_,
                              capInputs,
                              domain_.read().capabilities().physicalMonitorsBlanked ||
                                  topologyPort().physicalMonitorsBlanked(),
                              blanking_.pendingLocked(),
                              blanking_.remainingMsLocked(nowMs),
                              physDisplayId,
                              sendBufferBytes(),
                              domain_.read(),
                              catalog_,
                              laneCoord_,
                              castKnown_,
                              castSearch_,
                              castPicture_,
                              visibleFailure,
                              [this](const Place& p, DeviceRef cs) { return spotLocked(p, cs); },
                              nowTp});
}

ScreenOverview ScreenService::chooseScreen() {
    std::shared_future<void> answer;
    if (worker_.joinable()) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!asked_.consent) {
            asked_.consent = std::make_shared<std::promise<void>>();
            consentAnswer_ = asked_.consent->get_future().share();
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
        if (!asked_.check) {
            asked_.check = std::make_shared<std::promise<ScreenCheck>>();
            checkAnswer_ = asked_.check->get_future().share();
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

// ---- Sessions & External Media ----

void ScreenService::onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) {
    for (const EndedSession& session : ended) {
        change([&](ScreenDomain& dom) { return endSessionLocked(dom, session, how); });
    }
}

void ScreenService::onScreenGrantLost(const EndedSession& session) {
    onSessionsEnded({session}, SessionEnding::Closed);
}

void ScreenService::onScreenPolicyChanged() {
    if (!settings_.allowed()) {
        change([](ScreenDomain& dom) { return dom.cmdStopEverywhere(EndReason::DisabledByHost); });
    } else if (!mediaSupport().screenAvailable) {
        change([](ScreenDomain& dom) { return dom.cmdStopEverywhere(EndReason::EncoderFailed); });
    }
    wake_->notify();
}

void ScreenService::settingsChanged() {
    configChanged_.store(true, std::memory_order_seq_cst);
    wake_->notify();
}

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
    const bool moved = change(
        [&](ScreenDomain& dom) -> DomainEffects {
            const DomainEffects effects =
                external_.startLocked(req, sink, physDisplayId, nowUs(), dom);
            if (req.launchApp && !req.appId.empty() && req.appId != DESKTOP_APP_ID) {
                Job job;
                job.kind = Job::Kind::StartApp;
                job.app = DESKTOP_APP;
                job.appId = req.appId;
                jobs_.push_back(std::move(job));
            }
            return effects;
        },
        ChangeNotify::DeferEpochToWorker);
    wake_->notify();
    if (!moved) { notifyChanged(); }
    return true;
}

bool ScreenService::updateExternalMedia(const ExternalMediaRequest& req) {
    bool needsImmediateKeyframe = false;
    {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (!external_.updateLocked(req, needsImmediateKeyframe)) { return false; }
    }
    external_.pictureSink().setTargetBitrateBps(req.initialBitrateBps);
    if (needsImmediateKeyframe) { external_.requestKeyframe(orderWakePort()); }
    wake_->notify();
    return true;
}

void ScreenService::stopExternalMedia() {
    external_.detachSinksOffLock();
    const bool moved = change([this](ScreenDomain& dom) { return external_.stopLocked(dom); },
                              ChangeNotify::DeferEpochToWorker);
    const bool onWorkerThread =
        activeRound() != nullptr ||
        (worker_.joinable() && std::this_thread::get_id() == worker_.get_id());
    if (worker_.joinable() && !onWorkerThread) {
        wake_->notify();
        external_.waitUntilDetached(mutex_, 2s);
    }
    if (!moved) { notifyChanged(); }
}

void ScreenService::setExternalStopCallback(std::function<void()> cb) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    external_.setStopCallbackLocked(std::move(cb));
}

void ScreenService::requestExternalKeyframe() noexcept {
    external_.requestKeyframe(orderWakePort());
}
void ScreenService::requestExternalRepair(uint32_t refFrame) noexcept {
    external_.requestRepair(refFrame, orderWakePort());
}
void ScreenService::setExternalTargetBitrateBps(uint64_t bps) noexcept {
    external_.setTargetBitrateBps(bps, orderWakePort());
}

// ---- Protocol v8 Multi-Stream & Governance API ----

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
    const bool committed =
        waitForLaneRoomAndCommit(needsNativeLane, [&](ScreenDomain& dom, bool&) -> DomainEffects {
            const DeviceRef ref = refOfLocked(caller.deviceId);
            Device& dev = devices_[caller.deviceId];
            dev.name = caller.name;
            dev.laneInfo.pairingKey = caller.pairingKey;
            dev.laneInfo.ipv4 = caller.ipv4;

            CreateStreamRequest resolvedReq = req;
            if (!resolvedReq.appId.empty()) {
                catalog_.promoteLibraryAppLocked(resolvedReq.appId, dom);
                const std::optional<AppRef> appRef = catalog_.findLocked(resolvedReq.appId);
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

            const uint32_t freshId = laneCoord_.freshStreamIdLocked(dom);
            outcome = dom.cmdCreateStream(ref, caller.deviceId, caller.name, role, resolvedReq,
                                          freshId, nowUs());
            if (outcome.error == DomainError::None) { dev.grant = grant; }
            return outcome.effects;
        });
    if (!committed) {
        outcome.error = DomainError::StreamLimitReached;
        return outcome;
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
        if (const StreamEntry* entry = domain_.read().findStream(outcome.streamId)) {
            if (outStream != nullptr) { *outStream = *entry; }
        }
        if (const StreamCredentials* cred = laneCoord_.findCredentialsLocked(outcome.streamId)) {
            if (outSalt != nullptr) { *outSalt = cred->salt; }
            if (outViewerTag != nullptr) { *outViewerTag = cred->viewerTag; }
            if (outPort != nullptr) { *outPort = laneCoord_.port(); }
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
    change([&](ScreenDomain& dom) -> DomainEffects {
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef = devIt != devices_.end() ? devIt->second.ref : 0U;
        outcome = dom.cmdPatchStream(callerRef, role, streamId, patch,
                                     laneCoord_.freshStreamIdLocked(dom), nowUs());
        if (outcome.error == DomainError::None && patch.sessionMode.has_value() &&
            sessionModeOverride_ != patch.sessionMode) {
            sessionModeOverride_ = patch.sessionMode;
            epoch_.move();
        }
        return outcome.effects;
    });
    if (outcome.error == DomainError::None) {
        const std::lock_guard<TrackedMutex> lock(mutex_);
        if (const StreamEntry* entry = domain_.read().findStream(outcome.streamId)) {
            if (outStream != nullptr) { *outStream = *entry; }
        }
        if (const StreamCredentials* cred = laneCoord_.findCredentialsLocked(outcome.streamId)) {
            if (outSalt != nullptr) { *outSalt = cred->salt; }
            if (outViewerTag != nullptr) { *outViewerTag = cred->viewerTag; }
            if (outPort != nullptr) { *outPort = laneCoord_.port(); }
        }
    }
    return outcome;
}

DomainDeleteStreamOutcome ScreenService::deleteStreamV8(const std::string& callerDeviceId,
                                                        DeviceRole role, uint32_t streamId,
                                                        bool stopApp) {
    DomainDeleteStreamOutcome outcome;
    change([&](ScreenDomain& dom) -> DomainEffects {
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef =
            callerDeviceId.empty() ? 0U : (devIt != devices_.end() ? devIt->second.ref : 0U);
        outcome = dom.cmdDeleteStream(callerRef, role, streamId, stopApp, nowUs());
        return outcome.effects;
    });
    return outcome;
}

DomainError ScreenService::setStreamInputPolicy(const std::string& callerDeviceId, DeviceRole role,
                                                uint32_t streamId, InputControlMode mode) {
    DomainError err = DomainError::None;
    change([&](ScreenDomain& dom) -> DomainEffects {
        const auto devIt = devices_.find(callerDeviceId);
        const DeviceRef callerRef =
            callerDeviceId.empty() ? 0U : (devIt != devices_.end() ? devIt->second.ref : 0U);
        DomainEffects effects;
        err = dom.cmdSetInputPolicy(callerRef, role, streamId, mode, effects);
        return effects;
    });
    return err;
}

DomainError ScreenService::setPanicMuteGuests(DeviceRole role, bool muted) {
    DomainError err = DomainError::None;
    change([&](ScreenDomain& dom) -> DomainEffects {
        DomainEffects effects;
        err = dom.cmdSetPanicMute(role, muted, effects);
        return effects;
    });
    return err;
}

DomainMultiStreamView ScreenService::streamsRoster(const std::string& callerDeviceId,
                                                   DeviceRole role) {
    const std::lock_guard<TrackedMutex> lock(mutex_);
    const auto devIt = devices_.find(callerDeviceId);
    const DeviceRef callerRef = devIt != devices_.end() ? devIt->second.ref : 0U;
    DomainMultiStreamView out = projectStreamsRoster(domain_.read(), callerRef, role);
    enrichMultiStreamView(out, catalog_, castKnown_);
    return out;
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

void ScreenService::endCast(const CastEnding& ending) { applyCastEnding(ending); }

} // namespace satellite::screen
