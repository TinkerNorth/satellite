// SPDX-License-Identifier: LGPL-3.0-or-later

// Unified client ScreenDocument & admin ScreenOverview projection builder.
// Shares ONE readLaneTelemetry() and ONE readCastLaneTelemetry() helper across
// both client /api/screen and admin /api/screen/overview — eliminating telemetry
// copy-paste drift! Zero internal locks (caller holds `screen.state`).
#pragma once

#include "app/screen_lane_coordinator.h"
#include "app/screen_library_catalog.h"
#include "app/screen_worker_context.h"
#include "core/screen/host_capability_resolver.h"
#include "core/screen/screen_api.h"
#include "core/screen/screen_domain.h"
#include "core/screen/screen_projections.h"
#include "net/cast_lane.h"
#include "net/screen_lane.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

namespace satellite::screen {

struct LaneTelemetrySample {
    bool opened = false;
    uint64_t bitsPerSecond = 0ULL;
    uint64_t sentBitsPerSecond = 0ULL;
    uint32_t roundTripUs = 0U;
    std::optional<uint32_t> lossPerMillion;
    uint64_t framesSent = 0ULL;
    uint64_t bytesSent = 0ULL;
    uint32_t captureUs = 0U;
    uint32_t encodeUs = 0U;
    uint32_t hostQueueUs = 0U;
    uint32_t clientDecodeUs = 0U;
    uint32_t clientPipelineUs = 0U;
    uint32_t sentFps = 0U;
    uint32_t orderedFps = 0U;
    bool behind = false;
};

LaneTelemetrySample readLaneTelemetry(const ScreenLane& lane,
                                      ScreenClock::time_point now) noexcept;

CastSenderFigures readCastLaneTelemetry(const CastLane& lane,
                                        ScreenClock::time_point now) noexcept;

void enrichMultiStreamView(DomainMultiStreamView& view, const ScreenLibraryCatalog& catalog,
                           const std::map<CastRef, CastDevice>& castKnown);

struct ScreenDocumentContext {
    DeviceRef callerRef = 0U;
    DeviceRole callerRole = DeviceRole::Guest;
    const ScreenDomain& domain;
    const ScreenLibraryCatalog& catalog;
    const ScreenLaneCoordinator& laneCoord;
    const std::map<CastRef, CastDevice>& castKnown;
    const CapabilityResolverInputs& capInputs;
    CaptureStrategy captureStrategy = CaptureStrategy::Mirror;
    std::optional<SessionModeKind> sessionModeOverride;
    SessionModeKind settingsSessionMode = SessionModeKind::Auto;
    std::optional<OnGameExit> onGameExitOverride;
    OnGameExit settingsOnGameExit = OnGameExit::Stop;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    HdrMode hdrMode = HdrMode::Auto;
    ScreenClock::time_point now{};
};

ScreenDocument buildScreenDocument(const ScreenDocumentContext& ctx);

struct ScreenOverviewContext {
    bool allowed = false;
    HostMediaSupport support{};
    uint16_t portInSettings = 0U;
    const char* reason = "";
    const char* soundReason = "";
    HostScreen hostScreen{};
    std::string encoderName;
    CaptureStrategy captureStrategy = CaptureStrategy::Mirror;
    bool softwareEncoder = false;
    bool fedoraStockMesa = false;
    bool canChooseScreen = false;
    std::string unavailable;
    std::string soundUnavailable;
    std::string soundOutput;
    const CapabilityResolverInputs& capInputs;
    bool physicalMonitorsBlanked = false;
    bool blankConfirmPending = false;
    int64_t blankConfirmRemainingMs = 0;
    std::string physicalDisplayId;
    size_t sendBufferBytes = 0U;
    const ScreenDomain& domain;
    const ScreenLibraryCatalog& catalog;
    const ScreenLaneCoordinator& laneCoord;
    const std::map<CastRef, CastDevice>& castKnown;
    const CastSearch& castSearch;
    const std::optional<CastPicture>& castPicture;
    const std::optional<ScreenOverview::CastFailure>& castFailure;
    std::function<ScreenOverview::Spot(const Place&, DeviceRef)> resolveSpot;
    ScreenClock::time_point now{};
};

ScreenOverview buildScreenOverview(const ScreenOverviewContext& ctx);

} // namespace satellite::screen
