// SPDX-License-Identifier: LGPL-3.0-or-later

// Ordered side-effect list and declarative convergence plan emitted by pure
// ScreenDomain transitions. Structural safety invariant: whenever the last
// virtual display departs while physical monitors are blanked, RestorePhysicalMonitors
// is ALWAYS emitted strictly before ReleaseVirtualDisplay (SAT-P0-2).
#pragma once

#include "core/screen/screen_domain_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

enum class DomainEffectKind : uint8_t {
    StartApp = 0,
    BringAppForward,
    AskAppToClose,
    CancelAppStart,

    OpenNativeLane,
    ReplaceNativeLane,
    UpdateNativeLanePicture,
    UpdateNativeLaneSound,
    UpdateNativeLaneRateTuning,
    CloseNativeLane,

    StartCast,
    SetCastSound,
    UpdateCastRateTuning,
    StopCast,
    SendCastNotice,

    // Ordering law: RestorePhysicalMonitors ALWAYS precedes ReleaseVirtualDisplay.
    RestorePhysicalMonitors,
    AcquireVirtualDisplay,
    ReleaseVirtualDisplay,

    SyncSessionInputPolicies,
    NotifyExternalStop,
};

struct DomainEffect {
    DomainEffectKind kind = DomainEffectKind::CloseNativeLane;

    // App fields
    AppRef app = DESKTOP_APP;
    bool force = false;

    // Stream / lane fields
    uint32_t streamId = 0U;
    uint32_t replacesStreamId = 0U;
    DeviceRef device = 0U;
    EndReason reason = EndReason::None;
    StreamParams params{};
    QuickSettings quickSettings{};
    ViewerSalt viewerSalt{};
    bool sound = false;

    // Cast fields
    CastRef cast = 0U;
    std::string noticeKind;
    std::string noticeLabel;
    std::optional<uint32_t> viewerCount;

    // Virtual display fields
    std::string displaySourceId;
    uint64_t virtualLeaseId = 0ULL;
    uint32_t virtualWidth = 1920U;
    uint32_t virtualHeight = 1080U;
    uint32_t virtualRefreshHz = 60U;
    bool virtualHdr10 = false;
};

using DomainEffects = std::vector<DomainEffect>;

// Declarative desired state for ScreenWorker supervisors, derived directly from
// ScreenDomain without duplicating mutable shadow state.
struct ConvergencePlan {
    struct WantedVideo {
        uint32_t streamId = 0U;
        StreamTransport transport = StreamTransport::NativeUdp;
        std::string displaySourceId;
        DisplaySourceKind displayKind = DisplaySourceKind::Physical;
        uint64_t virtualLeaseId = 0ULL;
        VideoParams video{};
        ViewerDescriptor baseViewer{};
        QuickSettings quickSettings{};
        EncodeProfileKey encodeKey{};
        bool allocatingDisplay = false;
    };

    struct WantedAudio {
        uint32_t streamId = 0U;
        StreamTransport transport = StreamTransport::NativeUdp;
        AudioRouteMode route = AudioRouteMode::Off;
        AudioSourceKind source = AudioSourceKind::SystemDefault;
        uint32_t targetPid = 0U;
        SoundStrategy soundStrategy = SoundStrategy::Auto;
        uint8_t channels = 2U;
    };

    std::vector<WantedVideo> videoStreams;
    std::vector<WantedAudio> audioStreams;
    uint8_t requiredCaptureChannels = 0U;
    bool muteHostSpeakers = false;
    bool shouldBlankPhysicalMonitors = false;
    bool keepHostAwake = false;
    bool hasAnyActiveMedia = false;
};

} // namespace satellite::screen
