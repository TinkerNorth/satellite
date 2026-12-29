// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core DTOs and narrow control/admin API interface implemented by
// ScreenService, consumed by src/net/ (routes_client, routes_admin,
// screen_json) and platform signs without pulling src/app/screen_service.h.
#pragma once

#include "core/catalog.h"
#include "core/screen/app_table.h"
#include "core/screen/apps_port.h"
#include "core/screen/cast_port.h"
#include "core/screen/check_step.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/lane_counters.h"
#include "core/screen/media_reasons.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_crypto_port.h"
#include "core/screen/screen_domain.h"
#include "core/screen/sound_port.h"
#include "core/screen/stream_params.h"
#include "core/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace satellite::screen {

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

struct LibraryDocument {
    uint32_t epoch = 0;
    uint64_t catalogVersion = 0;
    std::vector<FoundApp> apps;
};

struct ScreenCheck {
    // The first that failed, and why: one of the codes the dashboard has words for.
    CheckStep failedStep = CheckStep::None;
    const char* reason = "";
    std::string detail; // the platform's words
    int64_t code = 0;   // and its number
    // What the steps that worked gave.
    std::optional<HostScreen> captured;
    std::string encoder;
    bool softwareEncoder = false;
    std::optional<VideoCodec> codec;
    uint32_t frames = 0;
    std::optional<uint32_t> meanEncodeUs;
    bool heard = false;         // 48 kHz and stereo, as every source gives it
    size_t sendBufferBytes = 0; // 0 while the lane is down

    bool ok() const noexcept { return failedStep == CheckStep::None; }
    void fail(CheckStep step, const char* why, std::string words = {}, int64_t number = 0) {
        if (!ok()) return;
        failedStep = step;
        reason = why;
        detail = std::move(words);
        code = number;
    }
};

// Narrow control & admin port implemented by ScreenService and consumed by
// src/net/ routes and JSON codecs without depending on src/app/screen_service.h.
class IScreenServiceApi {
  public:
    virtual ~IScreenServiceApi() = default;

    virtual HostMediaSupport mediaSupport() const noexcept = 0;
    virtual HostMediaCapabilities hostCapabilities() = 0;
    virtual ScreenDocument view(const std::string& deviceId,
                                DeviceRole callerRole = DeviceRole::Guest) = 0;
    virtual ScreenAnswer put(const ScreenCaller& caller, const ScreenRequest& request) = 0;
    virtual CloseResult closeApp(const std::string& deviceId, const std::string& appId,
                                 bool force = false) = 0;
    virtual DomainCloseResult closeAppV8(const std::string& deviceId, DeviceRole role,
                                         const std::string& appId, bool force = false) = 0;
    virtual LibraryDocument library() = 0;
    virtual LibraryDocument refreshAppsNow() = 0;
    virtual ArtLookupResult lookupArt(std::string_view appId, AppArtVariant variant,
                                      std::string_view ifNoneMatch = {},
                                      bool allowFallback = true) = 0;
    virtual uint64_t catalogVersion() const = 0;
    virtual bool setCastOverlay(cast::StreamOverlayMode overlay) = 0;
    virtual bool startCastAdmin(const std::string& targetId, bool sound,
                                cast::StreamOverlayMode overlay = cast::StreamOverlayMode::Off) = 0;
    virtual bool sendCastNotice(const std::string& kind, const std::string& text,
                                uint32_t durationMs = 4000U,
                                std::optional<uint32_t> viewerCount = std::nullopt) = 0;
    virtual CastSearch castTargets(uint32_t askerIpv4) = 0;
    virtual ScreenOverview overview() = 0;
    virtual void stopShowing() = 0;
    virtual ScreenOverview restorePhysicalDisplays() = 0;
    virtual ScreenOverview beginBlankMonitorsConfirmation() = 0;
    virtual ScreenOverview confirmBlankMonitors() = 0;
    virtual ScreenOverview chooseScreen() = 0;
    virtual ScreenCheck check() = 0;
    virtual const LaneCounters& counters() const noexcept = 0;
    virtual size_t sendBufferBytes() const noexcept = 0;
    virtual uint16_t port() const noexcept = 0;
    virtual void settingsChanged() = 0;

    virtual DomainCreateStreamOutcome
    createStreamV8(const ScreenCaller& caller, DeviceRole role, const CreateStreamRequest& req,
                   StreamEntry* outStream = nullptr, StreamSalt* outSalt = nullptr,
                   ViewerTag* outViewerTag = nullptr, uint16_t* outPort = nullptr) = 0;
    virtual DomainPatchStreamOutcome
    patchStreamV8(const std::string& callerDeviceId, DeviceRole role, uint32_t streamId,
                  const PatchStreamRequest& patch, StreamEntry* outStream = nullptr,
                  StreamSalt* outSalt = nullptr, ViewerTag* outViewerTag = nullptr,
                  uint16_t* outPort = nullptr) = 0;
    virtual DomainDeleteStreamOutcome deleteStreamV8(const std::string& callerDeviceId,
                                                     DeviceRole role, uint32_t streamId,
                                                     bool stopApp = false) = 0;
    virtual DomainError setStreamInputPolicy(const std::string& callerDeviceId, DeviceRole role,
                                             uint32_t streamId, InputControlMode mode) = 0;
    virtual DomainError setPanicMuteGuests(DeviceRole role, bool muted) = 0;
    virtual DomainMultiStreamView streamsRoster(const std::string& callerDeviceId,
                                                DeviceRole role) = 0;
    virtual StreamRegistrySnapshot adminRegistrySnapshot() = 0;
};

} // namespace satellite::screen
