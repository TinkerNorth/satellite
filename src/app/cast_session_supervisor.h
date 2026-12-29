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

class ScreenService;

class CastSessionSupervisor {
  public:
    CastSessionSupervisor() = default;
    CastSessionSupervisor(const CastSessionSupervisor&) = delete;
    CastSessionSupervisor& operator=(const CastSessionSupervisor&) = delete;

    void convergeMedia(ScreenService& svc);
    void convergeDiscovery(ScreenService& svc);
    void dropActiveMedia(ScreenService& svc, bool sendCloseNotify);
    void onHostScreenRefreshed(ScreenService& svc, const HostScreen& screen, bool ready);

    cast::LaunchAppInfo buildLaunchAppInfo(ScreenService& svc, const FoundApp& entry) const;

    const std::optional<ActiveCastMedia>& activeCast() const noexcept { return activeCast_; }
    std::optional<ScreenClock::time_point> nextDtlsTimeout() const noexcept {
        return (activeCast_ && activeCast_->dtlsTimeoutAt) ? activeCast_->dtlsTimeoutAt
                                                           : std::nullopt;
    }

  private:
    void handleOffer(ScreenService& svc, CastRef device, const cast::OfferedStream& offered);
    void stepDtls(ScreenService& svc);

    std::optional<ActiveCastMedia> activeCast_;
    uint64_t nextCastLaneId_ = 1ULL;
    std::optional<cast::StreamFigures> lastCastFigures_;
};

} // namespace satellite::screen
