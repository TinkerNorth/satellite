// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core multi-stream registry & governance state machine (Protocol v8).
// Orchestrates up to MAX_ACTIVE_STREAMS concurrent native Dish, Cast WebRTC, and
// GameStream peer sessions across up to MAX_DISPLAY_SOURCES physical and virtual
// displays with refcounted display lease lifetimes, least-privilege guest input
// governance, panic-mute, and backward-compatible v6/v7 additive semantics.
//
// Zero OS headers, zero sockets, zero locks: mutated under ScreenService's
// `screen.state` mutex and returns pure declarative state/decision records.
#pragma once

#include "core/screen/display_rect_mailbox.h"
#include "core/screen/media_wire.h"
#include "core/screen/screen_director.h"
#include "core/screen/screen_epoch.h"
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
uint32_t quantizeBitrateBucketMbps(uint64_t bps) noexcept;

// Refcounted display source state. Virtual display lease lifetime and mode/HDR
// stability are strictly bound to `attachCount == 0` (never tied to creator).
struct DisplaySourceState {
    std::string sourceId; // physical display ID or "virtual:<clientId>"
    uint32_t displayKey = 0;
    DisplaySourceKind kind = DisplaySourceKind::Physical;
    std::string label;        // privacy-safe "Display N"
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

struct CreateStreamOutcome {
    RegistryError error = RegistryError::None;
    uint32_t streamId = 0;
    std::string displaySourceId;
    bool needsVirtualDisplayCreate = false;
    uint32_t maxVirtualDisplays = DEFAULT_MAX_VIRTUAL_DISPLAYS;
    std::string fallbackAttachDisplayId;
    std::vector<uint32_t> evictedStreams;
    std::vector<uint64_t> releasedVirtualLeases;
};

struct PatchStreamOutcome {
    RegistryError error = RegistryError::None;
    uint8_t fastPath = 1; // 1: atomic/rate/audio, 2: in-place rebind, 3: codec/full
    bool displayChanged = false;
    std::string detachedDisplayId;
    bool releaseDetachedVirtualDisplay = false;
    uint64_t releasedVirtualLeaseId = 0;
};

struct DeleteStreamOutcome {
    RegistryError error = RegistryError::None;
    bool existed = false;
    StreamTransport transport = StreamTransport::NativeUdp;
    std::string detachedDisplayId;
    bool releaseVirtualDisplay = false;
    uint64_t releasedVirtualLeaseId = 0;
};

struct StreamRegistryConfig {
    uint32_t maxVirtualDisplays = DEFAULT_MAX_VIRTUAL_DISPLAYS;
    bool virtualDisplayDriverAvailable = false;
    bool autoApproveGuestGamepad = true;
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

class StreamRegistry {
  public:
    explicit StreamRegistry(ScreenEpoch& epoch) noexcept : epoch_(epoch) {}

    void setConfig(const StreamRegistryConfig& cfg) noexcept;
    const StreamRegistryConfig& config() const noexcept { return config_; }

    void setHostScreen(const HostScreen& host) noexcept { hostScreen_ = host; }
    void setHostSoundAvailable(bool available) noexcept { hostSoundAvailable_ = available; }

    // Synchronizes physical displays from platform enumeration without touching
    // active virtual display sources or dropping live attach counts.
    void syncPhysicalDisplays(const std::vector<DisplayDescriptor>& physical);

    // Registers or updates an allocated virtual display source (called after
    // IVirtualDisplayPool::acquireDisplay succeeds).
    void bindVirtualDisplayLease(const std::string& sourceId, uint64_t leaseId, uint32_t width,
                                 uint32_t height, uint32_t refreshHz, bool hdr10);
    void markVirtualDisplayFirstFrame(const std::string& sourceId) noexcept;

    // Creates a new peer stream (Native, Cast, or GameStream).
    CreateStreamOutcome createStream(DeviceRef caller, std::string_view callerDeviceId,
                                     std::string_view callerDeviceName, DeviceRole callerRole,
                                     const CreateStreamRequest& req, uint32_t freshStreamId,
                                     uint64_t nowUs);

    // Backward-compatible legacy POST /api/screen handler: additive by default
    // (never evicts sibling viewers unless caller is Admin with takeOver=true).
    CreateStreamOutcome upsertLegacyStream(DeviceRef caller, std::string_view callerDeviceId,
                                           std::string_view callerDeviceName, DeviceRole callerRole,
                                           const ScreenPut& put, bool takeOver,
                                           uint32_t freshStreamId, uint64_t nowUs);

    // Live stream patch classified into Fast Path 1 / 2 / 3.
    PatchStreamOutcome patchStream(DeviceRef caller, DeviceRole callerRole, uint32_t streamId,
                                   const PatchStreamRequest& patch);

    // Stops a single stream, decrements DisplaySourceState::attachCount, and
    // marks the virtual display lease for release ONLY when attachCount == 0.
    DeleteStreamOutcome deleteStream(DeviceRef caller, DeviceRole callerRole, uint32_t streamId,
                                     EndReason reason);

    // Registers an external GameStream / Moonlight peer stream so it shares
    // display, blanking, audio-mute, and roster visibility with Dish streams.
    CreateStreamOutcome registerExternalPeer(uint32_t streamId, std::string_view clientId,
                                             std::string_view clientName,
                                             const std::string& targetDisplayId,
                                             const VideoParams& video, bool withAudio,
                                             uint64_t nowUs);
    DeleteStreamOutcome unregisterExternalPeer(uint32_t streamId, EndReason reason);

    // Ends all streams owned by a disconnected device (preserving Cast streams
    // unless `includeCast == true` for device removal / full stop).
    std::vector<DeleteStreamOutcome> endDeviceStreams(DeviceRef device, EndReason reason,
                                                      bool includeCast = false);

    // Input governance: Admin may modify any stream; Guest may only self-downgrade.
    RegistryError setInputPolicy(DeviceRef caller, DeviceRole callerRole, uint32_t streamId,
                                 InputControlMode requestedMode);
    RegistryError setPanicMuteGuests(DeviceRole callerRole, bool muted);
    bool panicMutedGuests() const noexcept { return panicMutedGuests_; }

    // Refcounted host policies:
    //   - Never blank physical monitors if any active stream uses a physical display
    //     or no virtual display has delivered its first frame.
    //   - Never mute host speakers if any active audio stream requests PcOnly or Both.
    bool shouldBlankPhysicalMonitors() const noexcept;
    bool shouldMuteHostSpeakers() const noexcept;
    bool hasAnyActiveAudioStream() const noexcept;
    bool canResetDisplayMode(const std::string& sourceId) const noexcept;
    uint32_t activeVirtualDisplayCount() const noexcept;
    uint32_t activeCastStreamCount() const noexcept;
    size_t activeStreamCount() const noexcept { return streams_.size(); }

    const StreamEntry* findStream(uint32_t streamId) const noexcept;
    const StreamEntry* findDevicePrimaryStream(DeviceRef device) const noexcept;
    const DisplaySourceState* findDisplay(const std::string& sourceId) const noexcept;

    // Builds privacy-scoped snapshot: Admin sees full roster and friendly display
    // names; Guest sees ONLY their own streams and privacy-safe "Display N" labels.
    StreamRegistrySnapshot snapshotFor(DeviceRef caller, DeviceRole callerRole) const;
    StreamRegistrySnapshot adminSnapshot() const;

    // Default input policy for a role under current config & panic-mute state.
    StreamInputPolicy defaultInputPolicyFor(DeviceRole role) const noexcept;

  private:
    DisplaySourceState* findDisplayMut(const std::string& sourceId) noexcept;
    std::string primaryPhysicalDisplayId() const;
    void recordEnded(const StreamEntry& entry, EndReason reason);
    void touchEpoch() noexcept;

    ScreenEpoch& epoch_;
    StreamRegistryConfig config_{};
    HostScreen hostScreen_{};
    bool hostSoundAvailable_ = true;
    bool panicMutedGuests_ = false;
    std::vector<DisplaySourceState> displays_;
    std::vector<StreamEntry> streams_;
    std::vector<EndedStreamRecord> ended_;
};

} // namespace satellite::screen
