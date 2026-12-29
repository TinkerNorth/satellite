// SPDX-License-Identifier: LGPL-3.0-or-later

// Unified pure-core domain types for Satellite's screen, display, audio,
// multi-stream, Cast, and GameStream state machine (Round-3 architecture
// unification). Zero OS headers, zero sockets, zero locks.
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/media_wire.h"
#include "core/screen/screen_types.h"
#include "core/screen/stream_params.h"
#include "core/types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

// Canonical UPPER_SNAKE error codes for Protocol v8 REST responses (ERR-WIRE-11).
enum class DomainError : uint8_t {
    None = 0,
    InvalidRequest,
    ScreenNotGranted,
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
    SessionStartedByOther,
    VirtualDisplayDriverOutdated,
    VirtualDisplayDriverUnavailable,
    EncoderCapacityExhausted,
};

constexpr const char* domainErrorCode(DomainError err) noexcept {
    switch (err) {
    case DomainError::None:
        return "";
    case DomainError::InvalidRequest:
        return "INVALID_REQUEST";
    case DomainError::ScreenNotGranted:
        return "SCREEN_NOT_GRANTED";
    case DomainError::Forbidden:
        return "FORBIDDEN";
    case DomainError::TakeoverRequiresAdmin:
        return "TAKEOVER_REQUIRES_ADMIN";
    case DomainError::UnknownStream:
        return "UNKNOWN_STREAM";
    case DomainError::UnknownDisplay:
        return "UNKNOWN_DISPLAY";
    case DomainError::UnknownApp:
        return "UNKNOWN_APP";
    case DomainError::UnknownTarget:
        return "UNKNOWN_TARGET";
    case DomainError::ViewerNeeded:
        return "VIEWER_NEEDED";
    case DomainError::NothingPlayable:
        return "NOTHING_PLAYABLE";
    case DomainError::StreamLimitReached:
        return "STREAM_LIMIT_REACHED";
    case DomainError::CastLimitReached:
        return "CAST_LIMIT_REACHED";
    case DomainError::VirtualDisplayLimitReached:
        return "VIRTUAL_DISPLAY_LIMIT_REACHED";
    case DomainError::SessionStartedByOther:
        return "SESSION_STARTED_BY_OTHER";
    case DomainError::VirtualDisplayDriverOutdated:
        return "VIRTUAL_DISPLAY_DRIVER_OUTDATED";
    case DomainError::VirtualDisplayDriverUnavailable:
        return "VIRTUAL_DISPLAY_DRIVER_UNAVAILABLE";
    case DomainError::EncoderCapacityExhausted:
        return "ENCODER_CAPACITY_EXHAUSTED";
    }
    return "INVALID_REQUEST";
}

constexpr int domainErrorHttpStatus(DomainError err) noexcept {
    switch (err) {
    case DomainError::None:
        return 200;
    case DomainError::InvalidRequest:
    case DomainError::ViewerNeeded:
        return 400;
    case DomainError::ScreenNotGranted:
    case DomainError::Forbidden:
    case DomainError::TakeoverRequiresAdmin:
        return 403;
    case DomainError::UnknownStream:
    case DomainError::UnknownDisplay:
    case DomainError::UnknownApp:
    case DomainError::UnknownTarget:
        return 404;
    case DomainError::VirtualDisplayLimitReached:
    case DomainError::SessionStartedByOther:
        return 409;
    case DomainError::NothingPlayable:
        return 422;
    case DomainError::StreamLimitReached:
    case DomainError::CastLimitReached:
    case DomainError::VirtualDisplayDriverOutdated:
    case DomainError::VirtualDisplayDriverUnavailable:
    case DomainError::EncoderCapacityExhausted:
        return 503;
    }
    return 400;
}

// Bridges DomainError back to legacy RegistryError where callers still switch on it.
constexpr RegistryError toRegistryError(DomainError err) noexcept {
    switch (err) {
    case DomainError::None:
        return RegistryError::None;
    case DomainError::InvalidRequest:
        return RegistryError::InvalidRequest;
    case DomainError::ScreenNotGranted:
    case DomainError::Forbidden:
        return RegistryError::Forbidden;
    case DomainError::TakeoverRequiresAdmin:
        return RegistryError::TakeoverRequiresAdmin;
    case DomainError::UnknownStream:
        return RegistryError::UnknownStream;
    case DomainError::UnknownDisplay:
        return RegistryError::UnknownDisplay;
    case DomainError::UnknownApp:
        return RegistryError::UnknownApp;
    case DomainError::UnknownTarget:
        return RegistryError::UnknownTarget;
    case DomainError::ViewerNeeded:
        return RegistryError::ViewerNeeded;
    case DomainError::NothingPlayable:
        return RegistryError::NothingPlayable;
    case DomainError::StreamLimitReached:
    case DomainError::EncoderCapacityExhausted:
        return RegistryError::StreamLimitReached;
    case DomainError::CastLimitReached:
        return RegistryError::CastLimitReached;
    case DomainError::VirtualDisplayLimitReached:
    case DomainError::SessionStartedByOther:
        return RegistryError::VirtualDisplayLimitReached;
    case DomainError::VirtualDisplayDriverOutdated:
    case DomainError::VirtualDisplayDriverUnavailable:
        return RegistryError::VirtualDisplayDriverUnavailable;
    }
    return RegistryError::InvalidRequest;
}

// 3-way split of host configuration preference, hardware capability envelopes,
// and runtime active state (fixes RES-1 / RES-3 / MS-SAT-3C).
struct HostCapabilitiesState {
    HostPlatform platform = HostPlatform::Windows;
    uint32_t windowsBuild = WIN11_24H2_BUILD;

    // 1. User preference (immutable across runtime fallbacks).
    DisplayStrategy configuredDisplayStrategy = DisplayStrategy::Auto;
    bool matchClientMode = true;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    HdrMode hdrMode = HdrMode::Auto;
    bool blankPhysicalMonitors = false;
    std::string preferredPhysicalDisplayId;

    // 2. Independent capability envelopes (physical vs virtual).
    HostScreen rawHostScreen{};    // Raw OS primary display + encoders
    HostScreen physicalEnvelope{}; // Physical mirror envelope
    HostScreen virtualEnvelope{};  // Virtual display ceiling + encoders
    VirtualDisplayDriverInfo virtualDisplayDriver{};
    uint32_t maxVirtualDisplays = DEFAULT_MAX_VIRTUAL_DISPLAYS;
    bool virtualDisplayPoolReady = false;
    bool autoApproveGuestGamepad = false;

    // 3. Sound capabilities & runtime active capture channels.
    bool hostSoundAvailable = false;
    uint8_t hostSoundMaxChannels = 2U;
    uint8_t capturedAudioChannels = 2U;
    SoundStrategy configuredSoundStrategy = SoundStrategy::Auto;
    SoundStrategy activeSoundStrategy = SoundStrategy::LoopbackShared;
    bool soundFallbackFromMuteGuard = false;
    bool audioRecovering = false;
    bool soundStrategyLocked = false;

    // 4. Runtime active display state.
    DisplayStrategy activeDisplayStrategy = DisplayStrategy::PhysicalMirror;
    bool physicalMonitorsBlanked = false;

    SeparateScreenReason
    virtualDisplayUnavailableReason(uint32_t activeVirtualCount) const noexcept {
        if (virtualDisplayDriver.versionState == DriverVersionState::Outdated) {
            return SeparateScreenReason::DriverOutdated;
        }
        if (virtualDisplayDriver.versionState == DriverVersionState::Unhealthy) {
            return SeparateScreenReason::DriverUnhealthy;
        }
        if (!virtualDisplayPoolReady) {
            if (platform == HostPlatform::Windows) {
                if (windowsBuild > 0U && windowsBuild < WIN11_22H2_BUILD) {
                    return SeparateScreenReason::OsUnsupported;
                }
                if (!virtualDisplayDriver.installed ||
                    virtualDisplayDriver.versionState == DriverVersionState::NotInstalled) {
                    return SeparateScreenReason::DriverNotInstalled;
                }
                return SeparateScreenReason::DriverUnhealthy;
            }
            return SeparateScreenReason::OsUnsupported;
        }
        if (maxVirtualDisplays == 0U) { return SeparateScreenReason::SingleDisplayOnly; }
        if (activeVirtualCount >= maxVirtualDisplays) { return SeparateScreenReason::LimitReached; }
        return SeparateScreenReason::None;
    }

    SeparateScreenReason
    separateScreenReason(uint32_t activeVirtualCount,
                         bool hasUnusedPhysicalDisplay = false) const noexcept {
        const SeparateScreenReason vdReason = virtualDisplayUnavailableReason(activeVirtualCount);
        if (vdReason == SeparateScreenReason::None || hasUnusedPhysicalDisplay) {
            return SeparateScreenReason::None;
        }
        return vdReason;
    }

    bool canCreateSeparateScreen(uint32_t activeVirtualCount,
                                 bool hasUnusedPhysicalDisplay = false) const noexcept {
        return separateScreenReason(activeVirtualCount, hasUnusedPhysicalDisplay) ==
               SeparateScreenReason::None;
    }
};

// Privacy-safe per-display session summary for GET /api/screen `multiStream.sessions[]`
// and GET /api/screen/streams. Never contains peer deviceId, deviceName, or foreign streamId.
struct SessionSummary {
    std::string displayId{};
    std::string displayLabel{}; // Always "Display N" or "Virtual Display N" (ERR-WIRE-06)
    DisplaySourceKind displayKind = DisplaySourceKind::Physical;
    std::optional<AppRef> activeApp{};
    std::string activeAppId{};
    std::string activeAppName{};
    bool appStarting = false;
    uint32_t viewerCount = 0U;
    bool joinable = true;
    bool isOwn = false;
    bool hasAudio = false;
    bool includesCast = false;
    CastRef castRef = 0U;
    std::string castTargetName{}; // Public mDNS TV name only (never paired client name)
    bool operator==(const SessionSummary&) const = default;
};

// Rich domain snapshot extending StreamRegistrySnapshot with anonymous session
// summaries and canonical snake_case separateScreenReason / virtualDisplayUnavailableReason.
struct DomainMultiStreamView {
    bool supported = true;
    DeviceRole callerRole = DeviceRole::Guest;
    StreamRegistrySnapshot snapshot{};
    std::vector<SessionSummary> sessions{};
    uint32_t activeStreamCount = 0U;
    uint32_t activeViewerCount = 0U;
    uint32_t activeVideoStreams = 0U;
    uint32_t otherActiveVideoStreams = 0U;
    bool canJoinActiveStream = false;
    bool canStartSeparateScreen = false;
    bool canCreateVirtualDisplay = false;
    bool hasUnusedPhysicalDisplay = false;
    SeparateScreenReason separateScreenReason = SeparateScreenReason::None;
    SeparateScreenReason virtualDisplayUnavailableReason = SeparateScreenReason::None;
    uint8_t capturedAudioChannels = 2U;
};

// Extended close-app outcome supporting MS-SAT-5 authorization (403 FORBIDDEN).
enum class DomainCloseResult : uint8_t {
    Ok = 0,
    UnknownApp,
    NotClosable,
    Forbidden,
};

// Cast audio is enabled when the route sends audio with the stream or to both TV & PC
// (ERR-WIRE-04).
constexpr bool castAudioEnabledForRoute(AudioRouteMode route) noexcept {
    return route == AudioRouteMode::WithStream || route == AudioRouteMode::Both;
}

// Unified stream record owned by ScreenDomain (merges public StreamEntry and
// internal negotiation/legacy metadata into one vector — zero parallel scans).
struct ManagedStream {
    StreamEntry entry{};
    ViewerDescriptor effectiveViewer{};
    std::optional<VideoParams> shape;
    ViewerSalt viewerSalt{};
    bool legacyManaged = false;
};

} // namespace satellite::screen
