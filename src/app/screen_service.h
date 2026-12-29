// SPDX-License-Identifier: LGPL-3.0-or-later

// The owner of the PC's screen. It holds the single unified source of truth
// (core/screen/screen_domain.h) under one lock (`screen.state`), turns domain
// effects into streams on the lane and jobs on ScreenWorker, and coordinates four
// RoleOwned<..., ThreadRole::ScreenWorker> supervisors:
//   * PicturePipelineSupervisor
//   * AudioPipelineSupervisor
//   * CastSessionSupervisor
//   * ScreenSelfCheckRunner
//
// Zero new mutexes, zero lock-nesting edges, zero blocking port calls under lock.
#pragma once

#include "adapters/screen/audio_capture_hub.h"
#include "adapters/screen/encode_pipeline_pool.h"
#include "app/audio_pipeline_supervisor.h"
#include "app/cast_media_bridge.h"
#include "app/cast_session_supervisor.h"
#include "app/picture_pipeline_supervisor.h"
#include "app/screen_check.h"
#include "app/screen_self_check_runner.h"
#include "app/screen_worker_context.h"
#include "core/catalog.h"
#include "core/ports.h"
#include "core/role_owned.h"
#include "core/screen/app_table.h"
#include "core/screen/apps_port.h"
#include "core/screen/cast_port.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/keep_awake_port.h"
#include "core/screen/media_reasons.h"
#include "core/screen/media_socket_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_domain.h"
#include "core/screen/screen_epoch.h"
#include "core/screen/screen_projections.h"
#include "core/screen/sound_port.h"
#include "core/screen/vdisplay_recovery.h"
#include "core/screen/virtual_display_pool.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "net/screen_lanes.h"
#include "net/timed_wake.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
    // Atomics behind both: read on any thread, also under the session service's lock.
    std::function<bool()> allowed{};
    std::function<uint16_t()> port{};
    // Optional D-95 strategy/HDR/blanking/sound readers (safe defaults when null).
    std::function<DisplayStrategy()> displayStrategy{};
    std::function<bool()> matchClientMode{};
    std::function<RefreshMultiplier()> refreshMultiplier{};
    std::function<bool()> blankPhysicalMonitors{};
    std::function<HdrMode()> hdrMode{};
    std::function<std::string()> physicalDisplayId{};
    std::function<SoundStrategy()> soundStrategy{};
    // Invoked when the 15-second blank-monitors confirmation timer expires without
    // confirmation, so the persisted setting is reverted cleanly.
    std::function<void()> onBlankMonitorsRolledBack{};
    // Additive D-99 session mode & game-exit behavior readers (safe defaults when null).
    std::function<OnGameExit()> onGameExit{};
    std::function<SessionModeKind()> sessionMode{};
    std::function<bool()> discoverLocalGames{};
    // Optional paired-device inventory for Native Dish TV vs Cast deduplication.
    std::function<std::vector<PairedDevice>()> pairedDevices{};
};

// A paired device that proved its key, and the address it asked from.
struct ScreenCaller {
    std::string deviceId{};
    std::string name{};
    CryptoKey pairingKey{};
    uint32_t ipv4 = 0; // network byte order
    DeviceRole role = DeviceRole::Guest;
};

// What a person changed (docs/contract.md, "Write"). A part that is left out stays.
struct ScreenRequest {
    std::optional<std::string> app;
    std::optional<PictureTarget> video;
    std::string castTarget; // for PictureTarget::Cast
    std::optional<SoundTarget> audio;
    uint32_t keep = 0;
    std::optional<ViewerDescriptor> viewer;
    // Additive Protocol 7 fields.
    std::optional<SessionModeKind> sessionMode;
    std::optional<OnGameExit> onGameExit;
    std::optional<QuickSettings> quickSettings;
};

enum class ScreenAnswer : uint8_t {
    Ok,
    UnknownApp,
    UnknownTarget,
    ViewerNeeded,
    NothingPlayable,
    NotGranted, // the device has no session that may see the screen
    NotReady,   // the lane is not up, or had no room for a stream for a second
};

struct ShownApp {
    FoundApp app;
    bool closing = false; // asked to close, and still running
    AppCloseState closeState = AppCloseState::None;
};

// Live per-stage telemetry snapshot read lock-free from LaneStatus atomics.
// Numeric updates never bump screenEpoch or emit MSG_SCREEN_STATE.
struct StreamTelemetry {
    uint32_t captureUs = 0;
    uint32_t encodeUs = 0;
    uint32_t hostQueueUs = 0;
    uint32_t networkRttUs = 0;
    uint32_t clientDecodeUs = 0;
    uint32_t clientPipelineUs = 0;
    uint32_t fps = 0;
    uint64_t bitrateBps = 0;
    uint64_t targetBitrateBps = 0;
    std::optional<uint32_t> lossPerMillion;
    VideoCodec codec = VideoCodec::H264;
    bool hdr10 = false;
    DisplayStrategy displayMode = DisplayStrategy::PhysicalMirror;
    DisplayStrategy strategyActive = DisplayStrategy::PhysicalMirror;
    SoundStrategy soundStrategyActive = SoundStrategy::LoopbackShared;
    std::string encoderName;
    bool softwareEncoder = false;
};

// What one device may read of the state, with the strings the state does not hold.
struct ScreenDocument {
    ScreenView view;
    std::vector<ShownApp> apps; // in the order to show them
    std::optional<FoundApp> app;
    std::optional<CastDevice> cast;
    std::string endedApp; // the id, for view.ended
    StreamSalt salt{};
    ViewerTag viewerTag{};
    uint16_t port = 0;
    std::optional<CaptureStrategy> captureStrategy = std::nullopt;
    SoundStrategy soundStrategyActive = SoundStrategy::LoopbackShared;
    uint8_t capturedAudioChannels = 2U;
    bool audioRecovering = false;
    bool soundStrategyLocked = false;
    std::optional<StreamTelemetry> telemetry;
    // Additive D-99 session mode & game-exit fields.
    std::string sessionMode = "desktop"; // "game" | "desktop"
    OnGameExit onGameExit = OnGameExit::Desktop;
    bool cursorSeparate = false;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    HdrMode hdrMode = HdrMode::Auto;
    // Additive Protocol v8 multi-stream snapshot scoped strictly to caller-own streams
    // (preserving peer-privacy invariant on GET /api/screen) + anonymous sessions[].
    bool callerIsAdmin = false;
    StreamRegistrySnapshot multiStream;
    DomainMultiStreamView multiStreamView;
};

// What the operator reads: their own PC, so devices and apps are named.
struct ScreenOverview {
    struct Viewer {
        std::string deviceId;
        std::string name;
        uint32_t stream = 0;
        StreamParams params;
        bool opened = false;
        uint64_t bitsPerSecond = 0;
        uint32_t roundTripUs = 0;
        std::optional<uint32_t> lossPerMillion; // nothing until a report measured it
        uint64_t framesSent = 0;
        uint64_t bytesSent = 0;
        uint32_t captureUs = 0;
        uint32_t encodeUs = 0;
        uint32_t hostQueueUs = 0;
        uint32_t clientDecodeUs = 0;
        uint32_t clientPipelineUs = 0;
        uint32_t sentFps = 0;           // measured: the frames sent in the last second
        uint64_t sentBitsPerSecond = 0; // measured: the bits of those frames
        uint32_t orderedFps = 0;        // the most the PC orders now
        bool behind = false;
        DisplayStrategy strategyActive = DisplayStrategy::PhysicalMirror;
        SoundStrategy soundStrategyActive = SoundStrategy::LoopbackShared;
    };
    // Where the picture or the sound is.
    struct Spot {
        Place::Kind on = Place::Kind::None;
        std::string name;     // the device's, or the TV's
        std::string deviceId; // the device it is on, or the one that sent it to the TV
    };
    bool allowed = false;
    HostMediaSupport support;
    HostScreen screen;
    std::string encoder;
    CaptureStrategy captureStrategy = CaptureStrategy::Mirror;
    bool softwareEncoder = false;
    bool fedoraStockMesa = false;
    bool canChooseScreen = false;
    std::string unavailable;      // why, in the platform's words
    std::string soundUnavailable; // the same of the sound
    const char* reason = "";      // why, by the code the dashboard has words for
    const char* soundReason = "";
    std::string soundOutput; // the device the PC plays on, by its owner's name for it
    // Additive D-95 virtual display, HDR10, blanking & sound strategy state.
    DisplayStrategy displayStrategyConfigured = DisplayStrategy::Auto;
    DisplayStrategy displayStrategyActive = DisplayStrategy::PhysicalMirror;
    std::array<StrategyOptionStatus, 4> strategies{};
    VirtualDisplayDriverInfo virtualDisplayDriver;
    bool matchClientMode = true;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    bool blankPhysicalSupported = false;
    bool blankPhysicalEnabled = false;
    bool physicalMonitorsBlanked = false;
    bool blankConfirmPending = false;
    int64_t blankConfirmRemainingMs = 0;
    HdrMode hdrMode = HdrMode::Auto;
    bool hdr10Supported = false;
    std::string physicalDisplayId;
    std::vector<DisplayDescriptor> displays;
    SoundStrategy soundStrategyConfigured = SoundStrategy::Auto;
    SoundStrategy soundStrategyActive = SoundStrategy::LoopbackShared;
    std::array<StrategyOptionStatus, 3> soundStrategies{};
    bool soundFallbackFromMuteGuard = false;
    double soundPeriodMs = 5.0;
    uint8_t capturedAudioChannels = 2U;
    bool audioRecovering = false;
    bool soundStrategyLocked = false;
    uint16_t port = 0;
    uint16_t portInSettings = 0; // which another program may hold
    size_t sendBufferBytes = 0;  // the socket's room, as the system gave it
    std::vector<ShownApp> apps;
    std::optional<FoundApp> app;
    bool appStarting = false;
    Spot picture;
    Spot sound;
    SoundRouteKind soundRoute = SoundRouteKind::Picture;
    std::vector<Viewer> viewers;
    std::optional<CastDevice> cast;
    std::optional<CastPicture> castPicture; // how it goes there
    CastSearch castDevices;
    // How the last picture on a Cast device ended by itself, until there is another.
    struct CastFailure {
        std::string name;
        EndReason reason = EndReason::None;
        cast::CastTrouble trouble = cast::CastTrouble::LinkLost;
        std::string why;
    };
    std::optional<CastFailure> castFailure;
    // Additive Protocol v8 admin multi-stream roster snapshot.
    StreamRegistrySnapshot multiStream;
    DomainMultiStreamView multiStreamView;
};

// How long the service gives the others. The contract's numbers and its own; only a
// test that would sleep through one gives another.
struct ScreenWaits {
    SilenceLimits silence;
    std::chrono::microseconds appCloses{APP_CLOSE_WAIT_US};
    // Longer than any start of a capture or an encoder; after it the call is taken
    // for one that will not return.
    std::chrono::milliseconds portReturns{8000};
    std::chrono::milliseconds udpPortFrees{5000};        // between two tries of a taken one
    std::chrono::milliseconds castFailureStays{600'000}; // for the operator, as an `ended` does
    std::chrono::milliseconds checkAnswersWithin{12'000};
    std::chrono::milliseconds consentAnswersWithin{65'000};
    std::chrono::milliseconds blankConfirmTimeout{BLANKING_CONFIRM_TIMEOUT_MS};
    // D-99 launcher-handoff grace (0 in pure/legacy tests if overridden, 5 s default in prod).
    std::chrono::microseconds launcherHandoffGrace{0};
};

// External media attachment (used by the opt-in GameStream host adapter) to drive
// Satellite's capture/encode, virtual display, and 5 ms audio pipeline with zero
// locks and zero heap allocations on the media hot path.
struct ExternalMediaRequest {
    std::string appId; // empty or DESKTOP_APP_ID -> Desktop
    VideoParams video{};
    uint64_t initialBitrateBps = 20'000'000;
    uint64_t minBitrateBps = 5'000'000;
    uint64_t maxBitrateBps = 20'000'000;
    DisplayStrategy displayStrategy = DisplayStrategy::Auto;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X1;
    HdrMode hdrMode = HdrMode::Auto;
    bool matchClientMode = true;
    uint8_t audioChannels = 2; // 0 = no audio, 2 / 6 / 8
    uint8_t clientIdentitySlot = 1U;
    bool launchApp = true;
};

class IExternalMediaSink {
  public:
    virtual ~IExternalMediaSink() = default;
    // Hot-path callbacks from capture/encode & sound threads: zero locks, zero allocs.
    virtual void onExternalVideoFrame(const EncodedPicture& picture) noexcept = 0;
    virtual void onExternalAudioPcm5ms(const float* interleavedPcm,
                                       size_t totalSamples) noexcept = 0;
};

class ScreenService final : public IScreenSessionsPort {
  public:
    ScreenService(const ScreenPorts& ports, ScreenSettings settings, SessionService& sessions,
                  ScreenEpoch& epoch, ILogPort& log, GfMultiplyAdd parityKernel,
                  const ScreenWaits& waits = {},
                  std::shared_ptr<cast::CastMediaBridge> castMedia = nullptr);
    ~ScreenService() override;
    ScreenService(const ScreenService&) = delete;
    ScreenService& operator=(const ScreenService&) = delete;

    // Asks the ports what they can do and starts the worker. With nothing to show or
    // to hear there is no worker, no socket and no thread.
    void start();
    // Ends every stream with `Shutdown` and joins the threads.
    void stop();

    // Atomics only.
    HostMediaSupport mediaSupport() const noexcept;
    // Additive D-95 capabilities inventory for /api/server/capabilities.
    HostMediaCapabilities hostCapabilities();

    ScreenDocument view(const std::string& deviceId, DeviceRole callerRole = DeviceRole::Guest);
    ScreenAnswer put(const ScreenCaller& caller, const ScreenRequest& request);
    CloseResult closeApp(const std::string& deviceId, const std::string& appId, bool force = false);
    DomainCloseResult closeAppV8(const std::string& deviceId, DeviceRole role,
                                 const std::string& appId, bool force = false);
    // Full discovered local game & launcher catalog (GET /api/screen/library).
    struct LibraryDocument {
        uint32_t epoch = 0;
        uint64_t catalogVersion = 0;
        std::vector<FoundApp> apps;
    };
    LibraryDocument library();
    // Triggers an immediate on-demand app/library rescan (POST /api/screen/apps/refresh).
    LibraryDocument refreshAppsNow();
    // Thread-safe conditional offline artwork lookup backed by LibraryIndexService.
    // Never goes through onPort() and never acquires screen.state (mutex_).
    ArtLookupResult lookupArt(std::string_view appId, AppArtVariant variant,
                              std::string_view ifNoneMatch = {}, bool allowFallback = true);
    // Monotonic library catalog version (off onPort and off screen.state).
    uint64_t catalogVersion() const;
    // Offline artwork bytes for `id` (forwards to lookupArt; never uses onPort()).
    std::optional<AppArtFile> appArt(const std::string& appId, std::string_view variant);
    // Toggles the Cast receiver's Telemetry HUD live (`off`, `intro`, or `pinned`).
    bool setCastOverlay(cast::StreamOverlayMode overlay);
    // Starts or updates a Cast stream directly from the loopback admin UI or tray.
    // WEB-CAST-07: defaults to StreamOverlayMode::Off and requires settings_.allowed().
    bool startCastAdmin(const std::string& targetId, bool sound,
                        cast::StreamOverlayMode overlay = cast::StreamOverlayMode::Off);
    // Sends a transient notice banner to the active Cast receiver.
    bool sendCastNotice(const std::string& kind, const std::string& text,
                        uint32_t durationMs = 4000U,
                        std::optional<uint32_t> viewerCount = std::nullopt);
    // What the asking device can send the picture to; the search goes on for it.
    CastSearch castTargets(uint32_t askerIpv4);

    ScreenOverview overview();
    void stopShowing();
    // Immediately restores any blanked physical monitors (Layer 3/4 escape hatch)
    // and cancels any pending blank-monitors confirmation countdown. Routed onto
    // ScreenWorker so HttpAdmin/Gui never race on onPortSince_ (P1-4).
    ScreenOverview restorePhysicalDisplays();
    // Non-blocking variant for ThreadRole::Gui tray actions.
    void restorePhysicalDisplaysAsync() noexcept;
    // Arms the 15-second confirmation countdown when blanking is enabled.
    ScreenOverview beginBlankMonitorsConfirmation();
    // Confirms physical monitor blanking within the 15-second countdown window.
    ScreenOverview confirmBlankMonitors();
    // Triggers interactive OS screen-capture consent (e.g. Wayland portal picker)
    // on the worker thread and refreshes host support. Waits for completion.
    ScreenOverview chooseScreen();
    // Captures and encodes for a second with no viewer. Waits for the answer.
    ScreenCheck check();
    // Called on any thread, with no lock held, when `overview` may say something else.
    void setChangeCallback(std::function<void()> callback);
    const LaneCounters& counters() const noexcept { return lanes_.counters(); }
    size_t streamCount();
    bool hasActiveMedia();
    size_t sendBufferBytes() const noexcept { return ports_.socket.sendBufferBytes(); }
    // The one that is bound; 0: none.
    uint16_t port() const noexcept { return lanes_.port(); }

    // The port in the settings may be another one now.
    void settingsChanged();

    // External media attachment (opt-in GameStream host adapter).
    void launchExternalApp(const std::string& appId);
    bool startExternalMedia(const ExternalMediaRequest& req, IExternalMediaSink* sink);
    bool updateExternalMedia(const ExternalMediaRequest& req);
    void stopExternalMedia();
    void setExternalStopCallback(std::function<void()> cb);
    void requestExternalKeyframe() noexcept;
    void requestExternalRepair(uint32_t refFrame) noexcept;
    void setExternalTargetBitrateBps(uint64_t bps) noexcept;

    // Protocol v8 Multi-Stream & Governance API.
    DomainCreateStreamOutcome
    createStreamV8(const ScreenCaller& caller, DeviceRole role, const CreateStreamRequest& req,
                   StreamEntry* outStream = nullptr, StreamSalt* outSalt = nullptr,
                   ViewerTag* outViewerTag = nullptr, uint16_t* outPort = nullptr);
    DomainPatchStreamOutcome patchStreamV8(const std::string& callerDeviceId, DeviceRole role,
                                           uint32_t streamId, const PatchStreamRequest& patch,
                                           StreamEntry* outStream = nullptr,
                                           StreamSalt* outSalt = nullptr,
                                           ViewerTag* outViewerTag = nullptr,
                                           uint16_t* outPort = nullptr);
    DomainDeleteStreamOutcome deleteStreamV8(const std::string& callerDeviceId, DeviceRole role,
                                             uint32_t streamId, bool stopApp = false);
    DomainError setStreamInputPolicy(const std::string& callerDeviceId, DeviceRole role,
                                     uint32_t streamId, InputControlMode mode);
    DomainError setPanicMuteGuests(DeviceRole role, bool muted);
    DomainMultiStreamView streamsRoster(const std::string& callerDeviceId, DeviceRole role);
    StreamRegistrySnapshot registrySnapshot(const std::string& callerDeviceId, DeviceRole role);
    StreamRegistrySnapshot adminRegistrySnapshot();
    void setSessionModeFromClient(SessionModeKind mode);

    void onSessionsEnded(const std::vector<EndedSession>& ended, SessionEnding how) override;
    void onScreenGrantLost(const EndedSession& session) override;
    void onScreenPolicyChanged() override;

  private:
    friend class AudioPipelineSupervisor;
    friend class CastSessionSupervisor;
    friend class PicturePipelineSupervisor;
    friend class ScreenSelfCheckRunner;

    using Clock = ScreenClock;

    struct Device {
        DeviceRef ref = 0;
        std::string name;
        CryptoKey pairingKey{};
        uint32_t ipv4 = 0;
        uint64_t grant = 0; // of its newest write that was taken
    };
    struct Stream {
        DeviceRef device = 0;
        StreamParams params;
        StreamSalt salt{};
        ViewerTag viewerTag{};
        QuickSettings quickSettings{};
    };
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
        CastRef cast = 0;
        bool sound = false;
        bool force = false;
        EndReason reason = EndReason::None;
        uint32_t castPlay = 0;
        cast::StreamOverlayMode overlay = cast::StreamOverlayMode::Off;
        std::optional<CaptureStrategy> captureStrategy = std::nullopt;
        std::string noticeKind;
        std::string noticeText;
        uint32_t noticeDurationMs = 4000U;
        std::optional<uint32_t> viewerCount;
    };

    struct PendingSessionPolicySync {
        std::string deviceId;
        bool interactive = false;
        bool gamepad = false;
        uint32_t displayKey = 0U;
    };

    struct ActiveExternalMedia {
        ExternalMediaRequest req;
        IExternalMediaSink* sink = nullptr;
    };

    // Under the lock (`mutex_`).
    DeviceRef refOfLocked(const std::string& deviceId);
    Device* deviceOfLocked(DeviceRef ref);
    const std::string* idOfLocked(DeviceRef ref) const;
    ScreenOverview::Spot spotLocked(const Place& place, DeviceRef castSender) const;
    uint32_t freshStreamIdLocked() const;
    void applyDomainEffectsLocked(const DomainEffects& effects);
    void applyNativeLaneEffectLocked(const DomainEffect& effect);
    void applyAppEffectLocked(const DomainEffect& effect);
    void applyCastEffectLocked(const DomainEffect& effect);
    void applyVirtualDisplayEffectLocked(const DomainEffect& effect);
    void enrichMultiStreamViewLocked(DomainMultiStreamView& view) const;
    void makeNativeLaneLocked(uint32_t streamId, DeviceRef deviceRef, const StreamParams& params,
                              const QuickSettings& qs, const ViewerSalt& vSalt);
    void collectSessionPolicySyncsLocked(std::vector<PendingSessionPolicySync>& out) const;
    void syncSessionPoliciesUnlocked(const std::vector<PendingSessionPolicySync>& syncs);
    ScreenPut resolveLocked(const ScreenRequest& request) const;
    DomainEffects endSessionLocked(const EndedSession& session, SessionEnding how);
    bool hasRoomLocked() const;
    std::vector<ShownApp> shownAppsLocked(const ScreenView& view) const;
    void syncDomainCapabilitiesLocked();
    void promoteLibraryAppLocked(const std::string& appId);

    // Changes the state under the lock, then notifies outside it.
    void change(const std::function<DomainEffects()>& make);
    void notifyChanged();
    uint64_t nowUs() const noexcept;

    void joinWorker() noexcept;
    IVirtualDisplayPort& vdisplayPort() noexcept;
    IDisplayTopologyPort& topologyPort() noexcept;
    const IDisplayTopologyPort& topologyPort() const noexcept;
    DisplayStrategy configuredDisplayStrategy() const;
    bool configuredMatchClientMode() const;
    RefreshMultiplier configuredRefreshMultiplier() const;
    bool configuredBlankPhysicalMonitors() const;
    HdrMode configuredHdrMode() const;
    std::string configuredPhysicalDisplayId() const;
    SoundStrategy configuredSoundStrategy() const;
    OnGameExit configuredOnGameExit() const;
    SessionModeKind configuredSessionMode() const;
    std::string resolveActiveSessionModeLocked(const ScreenView& view,
                                               SessionModeKind settingsMode) const;
    int64_t steadyNowMs() const noexcept;
    void tickBlankConfirm();
    void recomputeStrategyDecisionsLocked(DisplayStrategyDecision& displayOut,
                                          SoundStrategyDecision& soundOut) const;
    DisplayStrategy
    effectiveDisplayStrategyForLocked(std::optional<DisplayStrategyPreference> pref) const;
    SoundStrategy effectiveSoundStrategyForLocked(std::optional<SoundStrategy> pref) const;
    HostScreen effectiveHostScreenForLocked(DisplayStrategy activeStrategy) const;
    bool hasActiveVideoDisplayOverrideLocked() const;

    // The worker's coordinator methods.
    void run();
    void runJobs();
    struct HostSupport {
        PictureSupport picture;
        SoundSupport sound;
    };
    HostSupport refreshSupport();
    void refreshApps();
    bool leaveLanes(bool forAnotherPort);
    void convergeLanes();
    void collectClosed();
    void tellDestinations();
    void watch();
    void watchSender();
    void answerConsent();
    void answerCheck();
    void failPicture(PictureReason reason, const std::string& detail);
    void pictureWorks();
    void failSound(SoundReason reason, int64_t code, const std::string& detail);
    void takeSoundAway(SoundReason reason, const std::string& detail);
    void giveSoundBack();
    void failStream(uint32_t stream, EndReason reason, const std::string& why);
    void failCast(EndReason reason, const std::string& why);
    std::optional<Clock::time_point> nextLook();
    // The Cast port's thread: a picture there ended by itself.
    void endCast(const CastEnding& ending);
    // Every call on a port goes through here, so one that never returns shows.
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
    std::shared_ptr<satellite::TimedWake> wake_;
    std::shared_ptr<cast::CastMediaBridge> castMediaBridge_;
    ScreenLanes lanes_; // its control calls are made under the lock while lanesUp_
    const Clock::time_point startedAt_ = Clock::now();

    TrackedMutex mutex_{"screen.state"};
    ScreenDomain domain_;
    AppTable apps_;
    std::vector<FoundApp> libraryApps_;
    std::string pinnedAppId_;
    std::optional<SessionModeKind> sessionModeOverride_;
    std::optional<OnGameExit> onGameExitOverride_;
    std::map<std::string, Device> devices_;
    std::map<uint32_t, Stream> streams_;
    std::vector<Job> jobs_;
    std::map<CastRef, CastDevice> castKnown_; // those found now, and the one in use
    CastSearch castSearch_;
    bool castAsked_ = false;
    uint32_t castPlays_ = 0; // counts the pictures sent to Cast devices
    uint32_t castPlay_ = 0;  // the one that is there; 0: none
    cast::StreamOverlayMode castOverlay_ = cast::StreamOverlayMode::Off;
    std::optional<CastPicture> castPicture_;
    std::optional<ScreenOverview::CastFailure> castFailure_;
    Clock::time_point castFailedAt_;
    HostScreen rawHostScreen_;
    HostScreen hostScreen_;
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
    VirtualDisplayDriverInfo virtualDisplayDriver_;
    std::vector<DisplayDescriptor> displays_;
    bool hdr10Supported_ = false;
    bool blankPhysicalSupported_ = false;
    bool physicalMonitorsBlanked_ = false;
    bool soundVirtualSinkSupported_ = false;
    bool soundVirtualSinkAvailable_ = false;
    bool soundMuteBreaksLoopback_ = false;
    double soundPeriodMs_ = 5.0;
    DisplayStrategyDecision displayDecision_{};
    SoundStrategyDecision soundDecision_{};
    BlankingConfirmGuard blankConfirm_;
    bool lanesUp_ = false;
    DeviceRef nextDevice_ = 1;
    std::shared_ptr<std::promise<ScreenCheck>> check_;
    std::shared_future<ScreenCheck> checkAnswer_;
    std::shared_ptr<std::promise<void>> consent_;
    std::shared_future<void> consentAnswer_;
    std::function<void()> changeCallback_;

    std::atomic<PictureReason> pictureReason_{PictureReason::NotOnThisSystem};
    std::atomic<PictureReason> pictureFailure_{PictureReason::None};
    std::atomic<SoundReason> soundReason_{SoundReason::NotOnThisSystem};
    std::atomic<SoundReason> soundFailure_{SoundReason::None};
    std::atomic<bool> portTaken_{false};
    std::atomic<bool> senderStuck_{false};
    std::atomic<int64_t> onPortSince_{0}; // steady clock ticks; 0: in no port
    std::atomic<bool> waitingForConsent_{false};
    std::atomic<CheckStep> checkStep_{CheckStep::None};
    std::atomic<bool> supportChanged_{false};
    std::atomic<bool> configChanged_{false};
    std::atomic<bool> appsChanged_{false};
    std::atomic<bool> castChanged_{false};
    std::atomic<bool> restoreDisplaysRequested_{false};
    std::atomic<bool> stopExternalRequested_{false};
    std::atomic<bool> externalEpochMoved_{false};
    std::atomic<uint8_t> clientSessionModeRequested_{0}; // 0=none, 1=auto, 2=game, 3=desktop
    std::atomic<bool> stopping_{false};
    std::condition_variable_any restoreDisplaysCv_;
    uint64_t restoreDisplaysDoneGen_ = 0U;
    std::function<void()> externalStopCallback_;

    // Hot-path lock-free audio/cursor/external sinks.
    AudioCaptureHub audioHub_;
    CursorLaneFanout cursorFanout_;
    ExternalPictureSink externalPictureSink_;
    ExternalSoundSink externalSoundSink_;

    // Pending worker queues drained by PicturePipelineSupervisor / CastSessionSupervisor.
    std::vector<PendingVirtualAcquire> pendingVirtualAcquires_;
    std::vector<uint64_t> pendingVirtualLeaseReleases_;
    std::optional<CastRef> pendingCastStop_;

    // Multi-stream zero-copy encode pool & order wake hub.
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

    // Four RoleOwned<..., ThreadRole::ScreenWorker> supervisors (0 new locks!).
    RoleOwned<AudioPipelineSupervisor, ThreadRole::ScreenWorker> audioSupervisor_;
    RoleOwned<CastSessionSupervisor, ThreadRole::ScreenWorker> castSupervisor_;
    RoleOwned<PicturePipelineSupervisor, ThreadRole::ScreenWorker> pictureSupervisor_;
    RoleOwned<ScreenSelfCheckRunner, ThreadRole::ScreenWorker> selfCheckRunner_;

    // Worker lane & watchdog state.
    uint16_t portAsked_ = 0;
    std::optional<Clock::time_point> bindAgainAt_;
    std::optional<Clock::time_point> stopBy_;
    std::vector<MediaAddress> toldDestinations_;
    uint64_t lastTurns_ = 0;
    Clock::time_point lastTurnAt_ = Clock::now();
    uint32_t maxReferenceDistance_ = 1;

    // External GameStream attachment state (guarded by mutex_).
    std::optional<ActiveExternalMedia> externalMedia_;
    uint64_t externalGen_ = 0U;
    uint64_t externalPictureGen_ = 0U;
    uint64_t externalSoundGen_ = 0U;
    bool externalPictureActive_ = false;
    bool externalSoundActive_ = false;
    std::condition_variable_any externalStopCv_;

    std::thread worker_;
};

} // namespace satellite::screen
