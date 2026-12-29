// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared pure-core screen, display, audio, Cast, and multi-stream value types
// (zero OS headers, zero sockets, zero locks).
#pragma once

#include "core/screen/app_close_policy.h"
#include "core/screen/display_rect_mailbox.h"
#include "core/screen/media_wire.h"
#include "core/screen/sound_route.h"
#include "core/screen/stream_params.h"
#include "core/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

// An app is a number its owner hands out, like a device: its id, kind and name
// stay with the owner (core/screen/app_table.h). 0 is the PC as it is, which
// nothing starts and nothing can exit.
using AppRef = uint8_t;
inline constexpr AppRef DESKTOP_APP = 0;
inline constexpr size_t MAX_APPS = 16;
inline constexpr AppRef UNLISTED_APP = 0xFF; // an id the host does not list

struct AppPresence {
    bool installed = false; // listed: found on this PC now
    bool running = false;
    bool operator==(const AppPresence&) const = default;
};
// Indexed by AppRef. Whatever a detector says, the desktop is installed and running.
using AppPresences = std::array<AppPresence, MAX_APPS>;
using AppFlags = std::array<bool, MAX_APPS>;
using AppCloseStates = std::array<AppCloseState, MAX_APPS>;

using CastRef = uint32_t; // 0 is no Cast device

enum class PictureTarget : uint8_t { None, Self, Cast };

// What a person changed. A part that is left out stays as it is.
struct ScreenPut {
    std::optional<AppRef> app; // may be UNLISTED_APP
    std::optional<PictureTarget> video;
    CastRef cast = 0; // for PictureTarget::Cast; 0: a target the host does not list
    std::optional<SoundTarget> audio;
    uint32_t keep = 0;
    std::optional<ViewerDescriptor> viewer;
    std::optional<QuickSettings> quickSettings;
};

enum class PutResult : uint8_t {
    Ok,
    UnknownApp,
    UnknownTarget,
    ViewerNeeded,
    NothingPlayable, // no codec the viewer decodes is one the host encodes, or no sound it plays
};

enum class CloseResult : uint8_t {
    Ok, // asked, stopped before it had started, or not running to begin with
    UnknownApp,
    NotClosable, // the desktop
};

enum class Where : uint8_t { None, Self, Other, Cast };

// What an ending was. `Sound`: one the device held alone.
enum class EndedWhat : uint8_t { Picture, Sound };

struct ScreenView {
    struct Stream {
        uint32_t id = 0;
        StreamParams params;
    };
    struct Ended {
        EndReason reason = EndReason::None;
        EndedWhat what = EndedWhat::Picture;
        std::optional<AppRef> app;
        uint32_t epoch = 0;
    };

    uint32_t epoch = 0;
    AppPresences apps{};
    AppFlags closing{}; // asked to close, and still running
    AppCloseStates closeState{};
    std::optional<AppRef> app;
    bool appStarting = false;
    Where video = Where::None;
    Where audio = Where::None;
    SoundRouteKind soundRoute = SoundRouteKind::Picture;
    CastRef cast = 0;       // when either is on a Cast device
    bool castIsOwn = false; // and this device sent it there
    std::optional<Stream> stream;
    std::optional<Ended> ended;
};

// Where the picture and the sound are, by the numbers their owner gave: for the PC's own
// operator, who may read which device it is.
struct ScreenPlaces {
    Place picture;
    Place sound;
    DeviceRef castSender = 0; // whose viewing a picture on a Cast device is
    bool operator==(const ScreenPlaces&) const = default;
};

// The contract's: how long an app that was asked to close is said to be closing
// before transitioning to `stillRunning` for Force close escalation (D-96).
inline constexpr uint64_t APP_CLOSE_WAIT_US = APP_CLOSE_GRACE_US;
// D-99 launcher-handoff grace: tolerate brief process exit during launcher -> game
// handoff (e.g. Steam reaper -> game exe) before treating the game as exited.
inline constexpr uint64_t LAUNCHER_HANDOFF_GRACE_US = 5'000'000;

enum class OnGameExit : uint8_t { Stop, Desktop, Launcher };

constexpr const char* onGameExitName(OnGameExit mode) noexcept {
    switch (mode) {
    case OnGameExit::Stop:
        return "stop";
    case OnGameExit::Desktop:
        return "desktop";
    case OnGameExit::Launcher:
        return "launcher";
    }
    return "desktop";
}

inline OnGameExit parseOnGameExit(std::string_view s) noexcept {
    if (s == "stop") return OnGameExit::Stop;
    if (s == "launcher") return OnGameExit::Launcher;
    return OnGameExit::Desktop;
}

enum class SessionModeKind : uint8_t { Auto, Game, Desktop };

constexpr const char* sessionModeKindName(SessionModeKind mode) noexcept {
    switch (mode) {
    case SessionModeKind::Auto:
        return "auto";
    case SessionModeKind::Game:
        return "game";
    case SessionModeKind::Desktop:
        return "desktop";
    }
    return "auto";
}

inline SessionModeKind parseSessionModeKind(std::string_view s) noexcept {
    if (s == "game") return SessionModeKind::Game;
    if (s == "desktop") return SessionModeKind::Desktop;
    return SessionModeKind::Auto;
}

// ── Protocol v8 Multi-Stream Limits & Types ─────────────────────────────────

inline constexpr size_t MAX_ACTIVE_STREAMS = 16U;
inline constexpr size_t MAX_DISPLAY_SOURCES = 12U;
inline constexpr size_t MAX_ENCODE_PIPELINES = 16U;
inline constexpr size_t MAX_AUDIO_SOURCES = 8U;
inline constexpr size_t MAX_CAST_LANES_V8 = 4U;
inline constexpr size_t MAX_ENDED_RECORDS = 64U;
inline constexpr uint32_t DEFAULT_MAX_VIRTUAL_DISPLAYS = 4U;
inline constexpr uint32_t HARD_MAX_VIRTUAL_DISPLAYS = 8U;

enum class StreamTransport : uint8_t {
    NativeUdp = 0,
    CastWebRtc = 1,
    GameStream = 2,
};

constexpr const char* streamTransportName(StreamTransport t) noexcept {
    switch (t) {
    case StreamTransport::NativeUdp:
        return "native";
    case StreamTransport::CastWebRtc:
        return "cast";
    case StreamTransport::GameStream:
        return "gamestream";
    }
    return "native";
}

enum class DisplaySourceKind : uint8_t {
    Physical = 0,
    Virtual = 1,
};

constexpr const char* displaySourceKindName(DisplaySourceKind k) noexcept {
    return k == DisplaySourceKind::Virtual ? "virtual" : "physical";
}

enum class DisplayRequestMode : uint8_t {
    Auto = 0,
    Attach = 1,
    CreateVirtual = 2,
    None = 3,
};

enum class StreamLifecycleState : uint8_t {
    Requested = 0,
    AllocatingDisplay = 1,
    StartingPipeline = 2,
    Live = 3,
    Reconfiguring = 4,
    Draining = 5,
    Ended = 6,
};

constexpr const char* streamLifecycleName(StreamLifecycleState s) noexcept {
    switch (s) {
    case StreamLifecycleState::Requested:
        return "requested";
    case StreamLifecycleState::AllocatingDisplay:
        return "allocating_display";
    case StreamLifecycleState::StartingPipeline:
        return "starting_pipeline";
    case StreamLifecycleState::Live:
        return "live";
    case StreamLifecycleState::Reconfiguring:
        return "reconfiguring";
    case StreamLifecycleState::Draining:
        return "draining";
    case StreamLifecycleState::Ended:
        return "ended";
    }
    return "ended";
}

// Binding input policy enum across all 6 repositories:
//   "interactive" -> Interactive
//   "gamepad_only" -> GamepadOnly
//   "view_only" -> ViewOnly
enum class InputControlMode : uint8_t {
    ViewOnly = 0,
    GamepadOnly = 1,
    Interactive = 2,
};

constexpr const char* inputControlModeName(InputControlMode m) noexcept {
    switch (m) {
    case InputControlMode::Interactive:
        return "interactive";
    case InputControlMode::GamepadOnly:
        return "gamepad_only";
    case InputControlMode::ViewOnly:
        return "view_only";
    }
    return "view_only";
}

inline std::optional<InputControlMode> parseInputControlMode(std::string_view text) noexcept {
    if (text == "interactive") return InputControlMode::Interactive;
    if (text == "gamepad_only") return InputControlMode::GamepadOnly;
    if (text == "view_only") return InputControlMode::ViewOnly;
    return std::nullopt;
}

enum class PointerArbitrationMode : uint8_t {
    LastActiveHysteresis = 0,
    FirstInteractive = 1,
    HostPinned = 2,
};

struct StreamInputPolicy {
    InputControlMode mode = InputControlMode::ViewOnly;
    bool allowGamepad = false;
    bool allowPointer = false;
    bool allowKeyboard = false;
    bool allowTouchPen = false;
    bool allowClipboard = false;
    PointerArbitrationMode pointerArbitration = PointerArbitrationMode::LastActiveHysteresis;

    static constexpr StreamInputPolicy fromMode(InputControlMode mode) noexcept {
        StreamInputPolicy p;
        p.mode = mode;
        switch (mode) {
        case InputControlMode::Interactive:
            p.allowGamepad = true;
            p.allowPointer = true;
            p.allowKeyboard = true;
            p.allowTouchPen = true;
            p.allowClipboard = true;
            break;
        case InputControlMode::GamepadOnly:
            p.allowGamepad = true;
            break;
        case InputControlMode::ViewOnly:
            break;
        }
        return p;
    }

    bool operator==(const StreamInputPolicy&) const = default;
};

// Binding v8 audio.route enum + 1-to-1 legacy translation:
//   "with_stream" <-> legacy "picture"
//   "device_only" <-> legacy "self"
//   "pc_only"
//   "both"
//   "off"         <-> legacy "none"
enum class AudioRouteMode : uint8_t {
    WithStream = 0,
    DeviceOnly = 1,
    PcOnly = 2,
    Both = 3,
    Off = 4,
};

constexpr const char* audioRouteModeName(AudioRouteMode m) noexcept {
    switch (m) {
    case AudioRouteMode::WithStream:
        return "with_stream";
    case AudioRouteMode::DeviceOnly:
        return "device_only";
    case AudioRouteMode::PcOnly:
        return "pc_only";
    case AudioRouteMode::Both:
        return "both";
    case AudioRouteMode::Off:
        return "off";
    }
    return "off";
}

inline std::optional<AudioRouteMode> parseAudioRouteMode(std::string_view text) noexcept {
    if (text == "with_stream") return AudioRouteMode::WithStream;
    if (text == "device_only") return AudioRouteMode::DeviceOnly;
    if (text == "pc_only") return AudioRouteMode::PcOnly;
    if (text == "both") return AudioRouteMode::Both;
    if (text == "off") return AudioRouteMode::Off;
    return std::nullopt;
}

constexpr AudioRouteMode audioRouteFromLegacy(SoundTarget target) noexcept {
    switch (target) {
    case SoundTarget::Picture:
        return AudioRouteMode::WithStream;
    case SoundTarget::Self:
        return AudioRouteMode::DeviceOnly;
    case SoundTarget::None:
        return AudioRouteMode::Off;
    }
    return AudioRouteMode::Off;
}

constexpr SoundTarget legacyAudioFromRoute(AudioRouteMode route) noexcept {
    switch (route) {
    case AudioRouteMode::WithStream:
    case AudioRouteMode::Both:
        return SoundTarget::Picture;
    case AudioRouteMode::DeviceOnly:
        return SoundTarget::Self;
    case AudioRouteMode::PcOnly:
    case AudioRouteMode::Off:
        return SoundTarget::None;
    }
    return SoundTarget::None;
}

enum class AudioSourceKind : uint8_t {
    SystemDefault = 0,
    ProcessTree = 1,
    SystemExclude = 2,
};

constexpr const char* audioSourceKindName(AudioSourceKind k) noexcept {
    switch (k) {
    case AudioSourceKind::SystemDefault:
        return "system_default";
    case AudioSourceKind::ProcessTree:
        return "app_process";
    case AudioSourceKind::SystemExclude:
        return "exclude_voice";
    }
    return "system_default";
}

inline std::optional<AudioSourceKind> parseAudioSourceKind(std::string_view text) noexcept {
    if (text == "system_default") return AudioSourceKind::SystemDefault;
    if (text == "app_process") return AudioSourceKind::ProcessTree;
    if (text == "exclude_voice") return AudioSourceKind::SystemExclude;
    return std::nullopt;
}

// Quantized encoding profile key used to collapse compatible viewers onto one
// SharedEncoderFanout without redundant GPU encode sessions.
struct EncodeProfileKey {
    uint32_t displaySourceKey = 0;
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    bool hdr10 = false;
    ChromaSubsampling chroma = ChromaSubsampling::Yuv420;
    uint32_t bitrateBucketMbps = 20;

    bool operator==(const EncodeProfileKey&) const = default;
};

// Snaps any bitrate (bps) to the nearest 20% geometric ladder bucket
// {4,5,6,8,10,12,15,19,24,30,38,48,60,75,95,120,150,200,250} Mbps.
inline constexpr uint32_t quantizeBitrateBucketMbps(uint64_t bps) noexcept {
    constexpr std::array<uint32_t, 19> BUCKETS = {
        4U,  5U,  6U,  8U,  10U, 12U,  15U,  19U,  24U,  30U,
        38U, 48U, 60U, 75U, 95U, 120U, 150U, 200U, 250U,
    };
    const uint64_t mbps = (bps + 500'000ULL) / 1'000'000ULL;
    uint32_t best = BUCKETS.front();
    uint64_t bestDiff = mbps > best ? (mbps - best) : (static_cast<uint64_t>(best) - mbps);
    for (const uint32_t candidate : BUCKETS) {
        const uint64_t diff =
            mbps > candidate ? (mbps - candidate) : (static_cast<uint64_t>(candidate) - mbps);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = candidate;
        }
    }
    return best;
}

// Refcounted display source state. Virtual display lease lifetime and mode/HDR
// stability are strictly bound to `attachCount == 0` (never tied to creator).
struct DisplaySourceState {
    std::string sourceId; // physical display ID or opaque "virtual:disp-<N>"
    uint32_t displayKey = 0;
    DisplaySourceKind kind = DisplaySourceKind::Physical;
    std::string label;        // privacy-safe "Display N" or "Virtual Display N"
    std::string friendlyName; // Admin-only
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
    bool hdr10 = false;
    bool primary = false;
    uint64_t virtualLeaseId = 0;
    bool deliveredFirstFrame = false;
    uint32_t attachCount = 0;
};

struct StreamEntry {
    uint32_t streamId = 0;
    DeviceRef ownerDevice = 0;
    std::string ownerDeviceId;
    std::string ownerDeviceName;
    DeviceRole ownerRole = DeviceRole::Admin;
    StreamTransport transport = StreamTransport::NativeUdp;
    StreamLifecycleState state = StreamLifecycleState::Live;

    std::string displaySourceId;
    uint32_t displayKey = 0;
    DisplaySourceKind displayKind = DisplaySourceKind::Physical;
    bool hasVideo = false;
    bool hasAudio = false;
    CastRef castRef = 0;

    StreamInputPolicy inputPolicy{};
    InputControlMode prePanicMode = InputControlMode::ViewOnly;
    AudioRouteMode audioRoute = AudioRouteMode::Off;
    AudioSourceKind audioSource = AudioSourceKind::SystemDefault;
    uint32_t audioTargetPid = 0;
    SoundStrategy soundStrategy = SoundStrategy::Auto;
    uint8_t audioChannels = 2;

    std::optional<AppRef> app;
    StreamParams params{};
    ViewerDescriptor baseViewer{};
    QuickSettings quickSettings{};
    EncodeProfileKey encodeKey{};
    std::string degradationReason;
    bool softwareEncoder = false;
    uint64_t createdAtUs = 0;
};

struct EndedStreamRecord {
    uint32_t streamId = 0;
    DeviceRef ownerDevice = 0;
    EndReason reason = EndReason::None;
    EndedWhat what = EndedWhat::Picture;
    std::optional<AppRef> app;
    uint32_t epoch = 0;
};

enum class RegistryError : uint8_t {
    None = 0,
    InvalidRequest,
    Forbidden,
    TakeoverRequiresAdmin,
    UnknownStream,
    UnknownDisplay,
    UnknownApp,
    UnknownTarget,
    ViewerNeeded,
    NothingPlayable,
    StreamLimitReached,
    CastLimitReached,
    VirtualDisplayLimitReached,
    VirtualDisplayDriverUnavailable,
};

constexpr const char* registryErrorCode(RegistryError err) noexcept {
    switch (err) {
    case RegistryError::None:
        return "";
    case RegistryError::InvalidRequest:
        return "INVALID_REQUEST";
    case RegistryError::Forbidden:
        return "FORBIDDEN";
    case RegistryError::TakeoverRequiresAdmin:
        return "TAKEOVER_REQUIRES_ADMIN";
    case RegistryError::UnknownStream:
        return "UNKNOWN_STREAM";
    case RegistryError::UnknownDisplay:
        return "UNKNOWN_DISPLAY";
    case RegistryError::UnknownApp:
        return "UNKNOWN_APP";
    case RegistryError::UnknownTarget:
        return "UNKNOWN_TARGET";
    case RegistryError::ViewerNeeded:
        return "VIEWER_NEEDED";
    case RegistryError::NothingPlayable:
        return "NOTHING_PLAYABLE";
    case RegistryError::StreamLimitReached:
        return "STREAM_LIMIT_REACHED";
    case RegistryError::CastLimitReached:
        return "CAST_LIMIT_REACHED";
    case RegistryError::VirtualDisplayLimitReached:
        return "VIRTUAL_DISPLAY_LIMIT_REACHED";
    case RegistryError::VirtualDisplayDriverUnavailable:
        return "VIRTUAL_DISPLAY_DRIVER_UNAVAILABLE";
    }
    return "INVALID_REQUEST";
}

struct CreateStreamRequest {
    StreamTransport transport = StreamTransport::NativeUdp;
    DisplayRequestMode displayMode = DisplayRequestMode::Auto;
    std::string targetDisplayId;
    uint32_t virtualWidth = 1920;
    uint32_t virtualHeight = 1080;
    uint32_t virtualRefreshHz = 60;
    bool virtualHdr10 = false;
    bool takeOver = false;
    CastRef castRef = 0;
    std::string appId;
    std::string castTarget;
    std::optional<AppRef> app;
    std::optional<InputControlMode> requestedInputMode;
    AudioRouteMode audioRoute = AudioRouteMode::WithStream;
    AudioSourceKind audioSource = AudioSourceKind::SystemDefault;
    uint32_t audioTargetPid = 0;
    SoundStrategy soundStrategy = SoundStrategy::Auto;
    std::optional<ViewerDescriptor> viewer;
    QuickSettings quickSettings{};
};

struct PatchStreamRequest {
    std::optional<DisplayRequestMode> displayMode;
    std::optional<std::string> targetDisplayId;
    std::optional<AudioRouteMode> audioRoute;
    std::optional<AudioSourceKind> audioSource;
    std::optional<uint32_t> audioTargetPid;
    std::optional<SoundStrategy> soundStrategy;
    std::optional<SessionModeKind> sessionMode;
    std::optional<QuickSettings> quickSettings;
};

struct StreamRegistrySnapshot {
    uint32_t epoch = 0;
    bool panicMutedGuests = false;
    uint32_t maxStreams = static_cast<uint32_t>(MAX_ACTIVE_STREAMS);
    uint32_t maxCastLanes = static_cast<uint32_t>(MAX_CAST_LANES_V8);
    uint32_t maxVirtualDisplays = DEFAULT_MAX_VIRTUAL_DISPLAYS;
    uint32_t activeVirtualDisplays = 0;
    std::vector<DisplaySourceState> displays;
    std::vector<StreamEntry> streams;
};

} // namespace satellite::screen
