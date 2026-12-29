// SPDX-License-Identifier: LGPL-3.0-or-later

// ScreenWorker-owned Cast WebRTC & discovery supervisor.
// Handles DTLS/SRTP/SCTP 'meta' DataChannel lifecycle, LaunchAppInfo art packaging
// (<= 35 KiB data URL, fetched off screen.state & off onPort()), Cast receiver notices
// (D-66 / viewerCount), and Cast media discovery/metrics sync.
#pragma once

#include "app/cast_media_bridge.h"
#include "app/screen_worker_context.h"

#include <optional>

namespace satellite::screen {

class ICastSupervisorHost;

class CastSessionSupervisor {
  public:
    CastSessionSupervisor() = default;
    CastSessionSupervisor(const CastSessionSupervisor&) = delete;
    CastSessionSupervisor& operator=(const CastSessionSupervisor&) = delete;

    void convergeMedia(ICastSupervisorHost& host);
    void convergeDiscovery(ICastSupervisorHost& host);
    void dropActiveMedia(ICastSupervisorHost& host, bool sendCloseNotify);
    void onHostScreenRefreshed(ICastSupervisorHost& host, const HostScreen& screen, bool ready);

    cast::LaunchAppInfo buildLaunchAppInfo(ICastSupervisorHost& host, const FoundApp& entry) const;

    const std::optional<ActiveCastMedia>& activeCast() const noexcept { return activeCast_; }
    std::optional<ScreenClock::time_point> nextDtlsTimeout() const noexcept {
        return (activeCast_ && activeCast_->dtlsTimeoutAt) ? activeCast_->dtlsTimeoutAt
                                                           : std::nullopt;
    }

  private:
    void handleOffer(ICastSupervisorHost& host, CastRef device, const cast::OfferedStream& offered);
    void stepDtls(ICastSupervisorHost& host);

    std::optional<ActiveCastMedia> activeCast_;
    uint64_t nextCastLaneId_ = 1ULL;
    std::optional<cast::StreamFigures> lastCastFigures_;
};

} // namespace satellite::screen
