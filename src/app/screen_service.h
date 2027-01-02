// SPDX-License-Identifier: LGPL-3.0-or-later

// Thin facade owning the PC's screen lifecycle. Composes:
//   * ScreenDomain (single source of truth under one TrackedMutex `screen.state`)
//   * 5 zero-lock collaborators: ScreenLibraryCatalog, PhysicalBlankingCoordinator,
//     ScreenLaneCoordinator, ExternalMediaBridge, ScreenProjectionBuilder
//   * 2 pure-core resolvers: HostCapabilityResolver, CastTargetEnricher
//   * 4 RoleOwned<..., ThreadRole::ScreenWorker> supervisors behind narrow ISupervisorHost
//
// Zero friend classes, zero new mutexes, zero new lock-order edges.
#pragma once

#include "adapters/screen/audio_capture_hub.h"
#include "adapters/screen/encode_pipeline_pool.h"
#include "app/audio_pipeline_supervisor.h"
#include "app/cast_media_bridge.h"
#include "app/cast_session_supervisor.h"
#include "app/external_media_bridge.h"
#include "app/physical_blanking_coordinator.h"
#include "app/picture_pipeline_supervisor.h"
#include "app/screen_check.h"
#include "app/screen_lane_coordinator.h"
#include "app/screen_library_catalog.h"
#include "app/screen_self_check_runner.h"
#include "app/screen_worker_context.h"
#include "app/supervisor_host.h"
#include "core/catalog.h"
#include "core/ports.h"
#include "core/role_owned.h"
#include "core/screen/apps_port.h"
#include "core/screen/cast_port.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/external_media_port.h"
#include "core/screen/host_capability_resolver.h"
#include "core/screen/keep_awake_port.h"
#include "core/screen/media_reasons.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_api.h"
#include "core/screen/screen_crypto_port.h"
#include "core/screen/screen_domain.h"
#include "core/screen/screen_epoch.h"
#include "core/screen/sound_port.h"
#include "core/screen/virtual_display_pool.h"
#include "core/screen/virtual_display_port.h"
#include "core/sys/timed_wake.h"
#include "core/tracked_mutex.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class SessionService;

namespace satellite::screen {

struct ScreenPorts {
    IPicturePort& picture;
    ISoundPort& sound;
    IAppsPort& apps;
    ICastPort& cast;
    IKeepAwakePort& keepAwake;
    IMediaSocket& socket;
    IVirtualDisplayPort* virtualDisplay = nullptr;
    IDisplayTopologyPort* topology = nullptr;
    IVirtualDisplayPool* virtualDisplayPool = nullptr;
    EncodePoolFactories encodePoolFactories{};
};

struct ScreenSettings {
    std::function<bool()> allowed{};
    std::function<uint16_t()> port{};
    std::function<DisplayStrategy()> displayStrategy{};
    std::function<bool()> matchClientMode{};
    std::function<RefreshMultiplier()> refreshMultiplier{};
    std::function<bool()> blankPhysicalMonitors{};
    std::function<HdrMode()> hdrMode{};
    std::function<std::string()> physicalDisplayId{};
    std::function<SoundStrategy()> soundStrategy{};
    std::function<void()> onBlankMonitorsRolledBack{};
    std::function<OnGameExit()> onGameExit{};
    std::function<SessionModeKind()> sessionMode{};
    std::function<bool()> discoverLocalGames{};
    std::function<std::vector<PairedDevice>()> pairedDevices{};
};

struct ScreenWaits {
    SilenceLimits silence;
    std::chrono::microseconds appCloses{APP_CLOSE_WAIT_US};
    std::chrono::milliseconds portReturns{8000};
    std::chrono::milliseconds udpPortFrees{5000};
    std::chrono::milliseconds castFailureStays{600'000};
    std::chrono::milliseconds checkAnswersWithin{12'000};
    std::chrono::milliseconds consentAnswersWithin{65'000};
    std::chrono::milliseconds blankConfirmTimeout{BLANKING_CONFIRM_TIMEOUT_MS};
    std::chrono::microseconds launcherHandoffGrace{0};
};

// Single-door wrapper around ScreenDomain: read-only access via read(), and
// mutable access exclusively via mutateLocked(), which Law A7 pins to the sole
// call inside ScreenService::change(). Zero friend classes required.
class ScreenDomainGate {
  public:
    explicit ScreenDomainGate(ScreenEpoch& epoch, uint64_t closeWaitUs) noexcept
        : domain_(epoch, closeWaitUs) {}
    ScreenDomainGate(const ScreenDomainGate&) = delete;
    ScreenDomainGate& operator=(const ScreenDomainGate&) = delete;

    const ScreenDomain& read() const noexcept { return domain_; }

    template <typename Fn> decltype(auto) mutateLocked(Fn&& fn) {
        return std::forward<Fn>(fn)(domain_);
    }

  private:
    ScreenDomain domain_;
};

class ScreenService final : public IScreenSessionsPort,
                            public IScreenServiceApi,
                            public IExternalMediaHost,
                            private IAudioSupervisorHost,
                            private ICastSupervisorHost,
                            private IPictureSupervisorHost,
                            private ISelfCheckHost {
  public:
    using LibraryDocument = satellite::screen::LibraryDocument;

    ScreenService(const ScreenPorts& ports, ScreenSettings settings, SessionService& sessions,
                  ScreenEpoch& epoch, ILogPort& log, GfMultiplyAdd parityKernel,
                  const ScreenWaits& waits = {},
                  std::shared_ptr<cast::CastMediaBridge> castMedia = nullptr,
                  IScreenCryptoPort* crypto = nullptr);
    ~ScreenService() override;
    ScreenService(const ScreenService&) = delete;
    ScreenService& operator=(const ScreenService&) = delete;

    IScreenCryptoPort& crypto() noexcept override { return crypto_; }

    void start();
    void stop();

    HostMediaSupport mediaSupport() const noexcept override;
    HostMediaCapabilities hostCapabilities() override;

    ScreenDocument view(const std::string& deviceId,
                        DeviceRole callerRole = DeviceRole::Guest) override;
    ScreenAnswer put(const ScreenCaller& caller, const ScreenRequest& request) override;
    CloseResult closeApp(const std::string& deviceId, const std::string& appId,
                         bool force = false) override;
    DomainCloseResult closeAppV8(const std::string& deviceId, DeviceRole role,
                                 const std::string& appId, bool force = false) override;
    LibraryDocument library() override;
    LibraryDocument refreshAppsNow() override;
    ArtLookupResult lookupArt(std::string_view appId, AppArtVariant variant,
                              std::string_view ifNoneMatch = {},
                              bool allowFallback = true) override;
    uint64_t catalogVersion() const override;
    std::optional<AppArtFile> appArt(const std::string& appId, std::string_view variant) override;

    bool setCastOverlay(cast::StreamOverlayMode overlay) override;
    bool startCastAdmin(const std::string& targetId, bool sound,
                        cast::StreamOverlayMode overlay = cast::StreamOverlayMode::Off) override;
    CastSearch castTargets(uint32_t askerIpv4) override;

    ScreenOverview overview() override;
    void stopShowing() override;
    ScreenOverview restorePhysicalDisplays() override;
    void restorePhysicalDisplaysAsync() noexcept;
    ScreenOverview beginBlankMonitorsConfirmation() override;
    ScreenOverview confirmBlankMonitors() override;
    ScreenOverview chooseScreen() override;
    ScreenCheck check() override;
    void setChangeCallback(std::function<void()> callback);

    const LaneCounters& counters() const noexcept override { return laneCoord_.counters(); }
    size_t streamCount();
    bool hasActiveMedia();
    size_t sendBufferBytes() const noexcept override { return ports_.socket.sendBufferBytes(); }
    uint16_t port() const noexcept override { return laneCoord_.port(); }
    void settingsChanged() override;

    void launchExternalApp(const std::string& appId) override;
    bool startExternalMedia(const ExternalMediaRequest& req, IExternalMediaSink* sink) override;
    bool updateExternalMedia(const ExternalMediaRequest& req) override;
    void stopExternalMedia() override;
    void setExternalStopCallback(std::function<void()> cb) override;
    void requestExternalKeyframe() noexcept override;
    void requestExternalRepair(uint32_t refFrame) noexcept override;
    void setExternalTargetBitrateBps(uint64_t bps) noexcept override;

    DomainCreateStreamOutcome
    createStreamV8(const ScreenCaller& caller, DeviceRole role, const CreateStreamRequest& req,
                   StreamEntry* outStream = nullptr, StreamSalt* outSalt = nullptr,
                   ViewerTag* outViewerTag = nullptr, uint16_t* outPort = nullptr) override;
    DomainPatchStreamOutcome patchStreamV8(const std::string& callerDeviceId, DeviceRole role,
                                           uint32_t streamId, const PatchStreamRequest& patch,
                                           StreamEntry* outStream = nullptr,
                                           StreamSalt* outSalt = nullptr,
                                           ViewerTag* outViewerTag = nullptr,
                                           uint16_t* outPort = nullptr) override;
    DomainDeleteStreamOutcome deleteStreamV8(const std::string& callerDeviceId, DeviceRole role,
                                             uint32_t streamId, bool stopApp = false) override;
    DomainError setStreamInputPolicy(const std::string& callerDeviceId, DeviceRole role,
                                     uint32_t streamId, InputControlMode mode) override;
    DomainError setPanicMuteGuests(DeviceRole role, bool muted) override;
    DomainMultiStreamView streamsRoster(const std::string& callerDeviceId,
                                        DeviceRole role) override;
    void setSessionModeFromClient(SessionModeKind mode);

    void onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) override;
    void onScreenGrantLost(const EndedSession& session) override;
    void onScreenPolicyChanged() override;

    struct Job {
        enum class Kind : uint8_t {
            StartApp,
            BringAppForward,
            AskAppToClose,
            CancelAppStart,
            StartCast,
            SetCastSound,
            StopCast,
            SetCastOverlay,
            PrepareCastApp,
            SendCastNotice
        };
        Kind kind = Kind::StartApp;
        AppRef app = DESKTOP_APP;
        std::string appId;
        FoundApp launchAppEntry{};
        bool hasLaunchAppEntry = false;
        CastRef cast = 0U;
        bool sound = false;
        bool force = false;
        EndReason reason = EndReason::None;
        uint32_t castPlay = 0U;
        cast::StreamOverlayMode overlay = cast::StreamOverlayMode::Off;
        std::optional<CaptureStrategy> captureStrategy = std::nullopt;
        std::string noticeKind;
        std::string noticeText;
        uint32_t noticeDurationMs = 4000U;
        std::optional<uint32_t> viewerCount;
    };

    // What somebody waits for. A round snapshots both at the top under one lock
    // so everything asked before it has started before either is answered.
    struct Questions {
        std::shared_ptr<std::promise<void>> consent;
        std::shared_ptr<std::promise<ScreenCheck>> check;
    };

    // Single coherent snapshot taken under one `screen.state` lock at the top of
    // every worker round; nothing below takeRoundInputs() reads inbound atomic flags.
    struct RoundInputs {
        bool stopping = false;
        bool supportChanged = false;
        bool configChanged = false;
        bool appsChanged = false;
        bool castChanged = false;
        bool castDiscoveryAsked = false;
        bool restoreDisplaysRequested = false;
        std::optional<SessionModeKind> requestedSessionMode;
        bool externalEpochMoved = false;
        bool externalStopRequested = false;
        std::function<void()> externalStopCallback;
        std::vector<Job> jobs;
        std::vector<CastEnding> castEndings;
        std::optional<CastRef> pendingCastStop;
        std::vector<PendingVirtualAcquire> pendingVirtualAcquires;
        std::vector<uint64_t> pendingVirtualLeaseReleases;
        Questions asked;
    };

    // Deterministic single-round hooks for table-driven interleaving tests
    // (called when the background worker thread is not running).
    RoundInputs takeRoundInputsForTest() { return takeRoundInputs(); }
    bool runRoundForTest(RoundInputs inputs);

  private:
    using Clock = ScreenClock;

    enum class ChangeNotify : uint8_t { Immediate, DeferEpochToWorker };

    struct Device {
        DeviceRef ref = 0U;
        std::string name;
        LaneDeviceInfo laneInfo{};
        uint64_t grant = 0ULL;
    };

    struct PendingSessionPolicySync {
        std::string deviceId;
        bool interactive = false;
        bool gamepad = false;
        uint32_t displayKey = 0U;
    };

    struct HostSupport {
        PictureSupport picture;
        SoundSupport sound;
    };

    // ---- Narrow supervisor host implementations (in screen_service_host.cpp) ----
    void runOnPort(const std::function<void()>& fn) override;
    void log(LogLevel level, const std::string& msg) const override { note(level, msg); }
    bool isStopping() const noexcept override;
    PictureLink::Wake senderWake() noexcept override { return laneCoord_.lanes().senderWake(); }

    AudioConvergenceSnapshot snapshotAudioConvergence() override;
    bool tryActivateExternalAudio(uint64_t externalGen, uint8_t channels) override;
    void onExternalAudioDetached() override;
    ISoundPort& soundPort() noexcept override { return ports_.sound; }
    AudioCaptureHub& audioHub() noexcept override { return audioHub_; }
    ExternalSoundSink& externalSoundSink() noexcept override { return external_.soundSink(); }
    void updateAudioRuntimeState(uint8_t capturedChannels, bool audioRecovering,
                                 bool soundStrategyLocked) override;
    void onSoundFailed(SoundReason reason, int64_t code, const std::string& detail) override {
        failSound(reason, code, detail);
    }
    void onSoundTemporarilyUnavailable(SoundReason reason, const std::string& detail) override {
        takeSoundAway(reason, detail);
    }

    ICastPort& castPort() noexcept override { return ports_.cast; }
    cast::CastMediaBridge* castMediaBridge() noexcept override { return castMediaBridge_.get(); }
    bool isSoundHealthy() const noexcept override {
        return soundReason_.load(std::memory_order_seq_cst) == SoundReason::None;
    }
    bool ensureLanesRunning() override;
    uint16_t boundMediaPort() const noexcept override { return laneCoord_.port(); }
    HostScreen currentHostScreen() override;
    ArtLookupResult lookupArtOffLock(std::string_view appId, AppArtVariant variant) override {
        return catalog_.lookupArt(appId, variant, {}, true);
    }
    void openCastLane(const CastLaneSetup& setup) override;
    void dropCastLane() override;
    CastLane* findCastLane(uint64_t laneId) noexcept override {
        return laneCoord_.lanes().findCast(laneId);
    }
    CastLane* activeCastLane() noexcept override { return laneCoord_.lanes().cast(); }
    bool installCastSrtpKeys(uint64_t laneId, const SrtpKeyMaterial& keys) override;
    void setCastLaneSound(bool sound) override;
    void wakeSender() noexcept override { laneCoord_.lanes().wakeSender(); }
    void detachCastFromPipelines() override;
    std::optional<CastRef> takePendingCastStop() override;
    CastDiscoveryDemand takeCastDiscoveryDemand() override;
    bool applyCastDiscoveryResult(uint32_t castPlay, CastSearch found,
                                  const std::optional<CastPicture>& picture,
                                  bool updateMetrics) override;
    void onCastFailed(EndReason reason, const std::string& why) override { failCast(reason, why); }

    bool takeRestoreDisplaysRequested() noexcept override;
    bool isRestoreDisplaysRequested() const noexcept override;
    void onPhysicalDisplaysRestored(bool physicalBlanked) override;
    std::vector<PendingVirtualAcquire> takePendingVirtualAcquires() override;
    std::vector<uint64_t> takePendingVirtualLeaseReleases() override;
    bool streamStillExists(uint32_t streamId) override;
    bool commitVirtualDisplayAcquired(uint32_t streamId, const std::string& sourceId,
                                      VirtualDisplayHandle handle,
                                      const VirtualDisplayHandleInfo& info) override;
    void onVirtualDisplayAcquireFailed(const std::string& sourceId, EndReason reason) override;
    void onVirtualDisplayFirstFrames(const std::vector<std::string>& sourceIds) override;
    bool maybeBlankPhysicalMonitorsForVirtual(const std::string& osVirtualDisplayId,
                                              uint64_t virtualFramesDelivered) override;
    PictureConvergenceSnapshot snapshotPictureConvergence() override;
    bool hasAnyCastStream() override;
    IPicturePort& picturePort() noexcept override { return ports_.picture; }
    IPicturePort& poolWakePort() noexcept override { return poolWakePort_; }
    IDisplayTopologyPort& topologyPort() noexcept override;
    const IDisplayTopologyPort& topologyPort() const noexcept;
    IVirtualDisplayPool* virtualDisplayPool() noexcept override {
        return ports_.virtualDisplayPool;
    }
    IKeepAwakePort& keepAwakePort() noexcept override { return ports_.keepAwake; }
    ScreenWorkerEncodePool& encodePool() noexcept override { return encodePool_; }
    CursorLaneFanout& cursorFanout() noexcept override { return cursorFanout_; }
    ExternalPictureSink& externalPictureSink() noexcept override { return external_.pictureSink(); }
    PictureLink* bindLanePicture(uint32_t streamId, bool isCast, IPicturePort& orderPort,
                                 const SendLimits& limits,
                                 ScreenLane** outCursorLane = nullptr) override;
    void clearLanePicture(uint32_t streamId, bool isCast) override;
    ScreenLane* findNativeLane(uint32_t streamId) override;
    bool tryActivateExternalPicture(uint64_t externalGen, bool inPlaceReconfigure,
                                    uint64_t bitrateBps, uint32_t fps,
                                    uint32_t maxFrameBytes) override;
    void onExternalPictureDetached() override;
    void recordActiveDisplayStrategy(DisplayStrategy activeStrategy,
                                     std::optional<DisplayStrategyPreference> viewerPref,
                                     bool physicalBlanked) override;
    void onPictureFailed(PictureReason reason, const std::string& detail) override {
        failPicture(reason, detail);
    }
    void onPictureWorking() override { pictureWorks(); }
    void onStreamFailed(uint32_t streamId, EndReason reason, const std::string& why) override {
        failStream(streamId, reason, why);
    }
    void onCastPictureFailed(EndReason reason, const std::string& why) override;

    void setCheckStep(CheckStep step) noexcept override {
        checkStep_.store(step, std::memory_order_seq_cst);
    }
    void setWaitingForConsent(bool waiting) noexcept override {
        waitingForConsent_.store(waiting, std::memory_order_seq_cst);
    }
    SelfCheckHostSupport refreshHostSupport() override;
    bool hasActivePicture() noexcept override { return pictureSupervisor_.get().isActive(); }
    const AttachedPicture& activeSinglePicture() noexcept override {
        return pictureSupervisor_.get().singlePicture();
    }
    const std::map<uint32_t, AttachedMultiPicture>& activeMultiPictures() noexcept override {
        return pictureSupervisor_.get().multiPictures();
    }
    LivePictureProgress readLivePictureProgress(uint32_t streamId, bool isCast) override;
    bool hasActiveAudio() noexcept override {
        return audioSupervisor_.get().portStarted() && audioHub_.hasActiveSubscribers();
    }
    bool hasExternalAudioSubscriber() noexcept override {
        return audioSupervisor_.get().hasSubscriber(GAMESTREAM_ATTACHMENT_ID);
    }
    bool hasEncodePool() const noexcept override {
        return static_cast<bool>(ports_.encodePoolFactories.makeCaptureHub) &&
               static_cast<bool>(ports_.encodePoolFactories.makeEncodePipeline);
    }
    IPicturePort& orderWakePort() noexcept override {
        return hasEncodePool() ? static_cast<IPicturePort&>(poolWakePort_) : ports_.picture;
    }
    IMediaSocket& mediaSocket() noexcept override { return ports_.socket; }
    satellite::TimedWake& workerWake() noexcept override { return *wake_; }
    bool isStoppedResponding() const noexcept override { return trouble().stoppedResponding; }
    bool isPortTaken() const noexcept override { return laneCoord_.portTaken(); }
    uint16_t configuredPort() const override { return settings_.port(); }
    bool ensureLanesRunningForCheck() override;
    void onSoundRecovered() override { giveSoundBack(); }

    // ---- Internal helpers ----
    DeviceRef refOfLocked(const std::string& deviceId);
    const Device* deviceOfLocked(DeviceRef ref) const;
    const std::string* idOfLocked(DeviceRef ref) const;
    ScreenOverview::Spot spotLocked(const Place& place, DeviceRef castSender) const;
    CapabilityResolverInputs capabilityInputsLocked() const;
    void applyDomainEffectsLocked(const DomainEffects& effects);
    void applyAppEffectLocked(const DomainEffect& effect);
    void applyCastEffectLocked(const DomainEffect& effect);
    void applyVirtualDisplayEffectLocked(const DomainEffect& effect);
    void collectSessionPolicySyncsLocked(std::vector<PendingSessionPolicySync>& out) const;
    void syncSessionPoliciesUnlocked(const std::vector<PendingSessionPolicySync>& syncs);
    ScreenPut resolveLocked(const ScreenRequest& request) const;
    DomainEffects endSessionLocked(ScreenDomain& dom, const EndedSession& session,
                                   SessionEnding how);
    bool waitForLaneRoomAndCommit(bool needsRoom,
                                  const std::function<DomainEffects(ScreenDomain&, bool&)>& fn);

    bool change(const std::function<DomainEffects(ScreenDomain&)>& make,
                ChangeNotify notify = ChangeNotify::Immediate);
    void notifyChanged();
    RoundInputs* activeRound() const noexcept;
    uint64_t nowUs() const noexcept;
    int64_t steadyNowMs() const noexcept;
    void joinWorker() noexcept;
    IVirtualDisplayPort& vdisplayPort() noexcept;

    DisplayStrategy configuredDisplayStrategy() const;
    bool configuredMatchClientMode() const;
    RefreshMultiplier configuredRefreshMultiplier() const;
    bool configuredBlankPhysicalMonitors() const;
    HdrMode configuredHdrMode() const;
    std::string configuredPhysicalDisplayId() const;
    SoundStrategy configuredSoundStrategy() const;

    void run();
    RoundInputs takeRoundInputs();
    bool runRound(RoundInputs inputs);
    void runJobs(std::vector<Job>& jobs);
    HostSupport refreshSupport();
    void refreshApps();
    void tickBlankConfirm();
    void convergeLanes();
    void collectClosed();
    void watch();
    void answerConsent(const std::shared_ptr<std::promise<void>>& asked);
    void answerCheck(const std::shared_ptr<std::promise<ScreenCheck>>& asked);
    void failPicture(PictureReason reason, const std::string& detail);
    void pictureWorks();
    void failSound(SoundReason reason, int64_t code, const std::string& detail);
    void takeSoundAway(SoundReason reason, const std::string& detail);
    void giveSoundBack();
    void failStream(uint32_t stream, EndReason reason, const std::string& why);
    void failCast(EndReason reason, const std::string& why);
    std::optional<Clock::time_point> nextLook();
    void endCast(const CastEnding& ending);
    void applyCastEnding(const CastEnding& ending);

    template <typename Call> auto onPort(Call&& call) {
        struct Inside {
            std::atomic<int64_t>& since;
            explicit Inside(std::atomic<int64_t>& s) : since(s) {
                since.store(Clock::now().time_since_epoch().count(), std::memory_order_seq_cst);
            }
            ~Inside() { since.store(0, std::memory_order_seq_cst); }
            Inside(const Inside&) = delete;
            Inside& operator=(const Inside&) = delete;
        };
        const Inside inside(onPortSince_);
        blockingRegion("screen.port");
        return std::forward<Call>(call)();
    }
    bool aCallHangs() const noexcept;
    LaneTrouble trouble() const noexcept;
    void note(LogLevel level, const std::string& message) const;

    ScreenPorts ports_;
    NullVirtualDisplayPort nullVirtualDisplay_;
    NullDisplayTopologyPort nullTopology_;
    ScreenSettings settings_;
    const ScreenWaits waits_;
    SessionService& sessions_;
    ScreenEpoch& epoch_;
    ILogPort& log_;
    IScreenCryptoPort& crypto_;
    std::shared_ptr<satellite::TimedWake> wake_;
    std::shared_ptr<cast::CastMediaBridge> castMediaBridge_;
    const Clock::time_point startedAt_ = Clock::now();

    mutable TrackedMutex mutex_{"screen.state"};
    ScreenDomainGate domain_;
    ScreenLibraryCatalog catalog_;
    PhysicalBlankingCoordinator blanking_;
    ScreenLaneCoordinator laneCoord_;
    ExternalMediaBridge external_;

    std::optional<SessionModeKind> sessionModeOverride_;
    std::optional<OnGameExit> onGameExitOverride_;
    std::map<std::string, Device> devices_;
    std::vector<Job> jobs_;
    std::vector<CastEnding> castEndings_;
    std::map<CastRef, CastDevice> castKnown_;
    CastSearch castSearch_;
    bool castAsked_ = false;
    uint32_t castPlays_ = 0U;
    uint32_t castPlay_ = 0U;
    cast::StreamOverlayMode castOverlay_ = cast::StreamOverlayMode::Off;
    std::optional<CastPicture> castPicture_;
    std::optional<ScreenOverview::CastFailure> castFailure_;
    Clock::time_point castFailedAt_{};

    HostScreen rawHostScreen_{};
    HostScreen hostScreen_{};
    uint32_t physicalScreenWidth_ = 0U;
    uint32_t physicalScreenHeight_ = 0U;
    uint32_t physicalScreenRefreshHz_ = 0U;
    CaptureStrategy captureStrategy_ = CaptureStrategy::Mirror;
    std::string encoderName_;
    bool softwareEncoder_ = false;
    bool fedoraStockMesa_ = false;
    bool canChooseScreen_ = false;
    std::string unavailable_;
    std::string soundUnavailable_;
    std::string soundOutput_;
    VirtualDisplayDriverInfo virtualDisplayDriver_{};
    std::vector<DisplayDescriptor> displays_;
    bool hdr10Supported_ = false;
    bool blankPhysicalSupported_ = false;
    bool soundVirtualSinkSupported_ = false;
    bool soundVirtualSinkAvailable_ = false;
    bool soundMuteBreaksLoopback_ = false;
    double soundPeriodMs_ = 5.0;
    DisplayStrategyDecision displayDecision_{};
    SoundStrategyDecision soundDecision_{};

    DeviceRef nextDevice_ = 1U;
    Questions asked_;
    std::shared_future<ScreenCheck> checkAnswer_;
    std::shared_future<void> consentAnswer_;
    std::function<void()> changeCallback_;

    std::atomic<PictureReason> pictureReason_{PictureReason::NotOnThisSystem};
    std::atomic<PictureReason> pictureFailure_{PictureReason::None};
    std::atomic<SoundReason> soundReason_{SoundReason::NotOnThisSystem};
    std::atomic<SoundReason> soundFailure_{SoundReason::None};
    std::atomic<int64_t> onPortSince_{0};
    std::atomic<bool> waitingForConsent_{false};
    std::atomic<CheckStep> checkStep_{CheckStep::None};
    std::atomic<bool> supportChanged_{false};
    std::atomic<bool> configChanged_{false};
    std::atomic<bool> appsChanged_{false};
    std::atomic<bool> castChanged_{false};
    std::atomic<uint8_t> clientSessionModeRequested_{0U};
    std::atomic<bool> stopping_{false};

    AudioCaptureHub audioHub_;
    CursorLaneFanout cursorFanout_;
    std::vector<PendingVirtualAcquire> pendingVirtualAcquires_;
    std::vector<uint64_t> pendingVirtualLeaseReleases_;
    std::optional<CastRef> pendingCastStop_;

    PipelineOrderWakeHub orderWakeHub_;
    class PoolWakePort final : public IPicturePort {
      public:
        explicit PoolWakePort(PipelineOrderWakeHub& hub) noexcept : hub_(hub) {}
        PictureSupport support() override { return {}; }
        PictureStartResult start(const PictureStart&, IPictureSink&) override { return {}; }
        void orderChanged() noexcept override { hub_.notifyAll(); }
        void stop() override {}
        void setChangeCallback(std::function<void()>) override {}

      private:
        PipelineOrderWakeHub& hub_;
    };
    PoolWakePort poolWakePort_;
    ScreenWorkerEncodePool encodePool_;

    RoleOwned<AudioPipelineSupervisor, ThreadRole::ScreenWorker> audioSupervisor_;
    RoleOwned<CastSessionSupervisor, ThreadRole::ScreenWorker> castSupervisor_;
    RoleOwned<PicturePipelineSupervisor, ThreadRole::ScreenWorker> pictureSupervisor_;
    RoleOwned<ScreenSelfCheckRunner, ThreadRole::ScreenWorker> selfCheckRunner_;

    uint32_t maxReferenceDistance_ = 1U;
    std::thread worker_;
};

} // namespace satellite::screen
