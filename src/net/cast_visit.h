// SPDX-License-Identifier: LGPL-3.0-or-later

// This PC at one Cast device, from the first connection to the last word: what
// core/cast/cast_session.h decides is done here, on the device's link. The device's proof is
// judged, and the stream it offers goes to the media side. One thread drives it, and nothing
// in it waits.
#pragma once

#include "core/cast/cast_media_port.h"
#include "core/cast/cast_session.h"
#include "net/cast_device_auth.h"
#include "net/cast_directory.h"
#include "net/cast_link.h"
#include "net/socket_wait.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace satellite::cast {

// What every visit shares.
struct VisitHost {
    const CastAnchors& anchors;
    ICastMedia& media;
    const std::function<int64_t()>& wallClockS; // for the dates of certificates
};

class CastVisit {
  public:
    // `sender`: what this PC goes by on the link.
    CastVisit(screen::CastRef device, AnnouncedDevice where, const VisitHost& host,
              std::string sender, uint8_t maxReconnectRetries = 0U);

    // Where the device is by now, for the next connection.
    void isAt(AnnouncedDevice where) { where_ = std::move(where); }
    void tell(const CastEvent& event, TimeMs now);
    // Hears and says what there is.
    void goOn(TimeMs now);

    // The picture asked for ended by itself, since this was last asked.
    std::vector<ReportEnd> takeEnds() { return std::exchange(ends_, {}); }
    bool isOver() const { return session_.idle(); }
    const CastSession& session() const noexcept { return session_; }

    bool hasPending() const noexcept { return link_.hasPending(); }
    std::optional<net::SocketWatch> watch() const { return link_.watch(); }
    TimeMs wakeAt() const;

  private:
    void act(const OpenLink& open);
    void act(const ChallengeDevice& challenge);
    void act(const JudgeProof& proof);
    void act(const Say& say);
    void act(const CloseLink& close);
    void act(const TakeOffer& taken);
    void act(const TakeCandidate& taken);
    void act(const SetStreamSound& set);
    void act(const DropStream& drop);
    void act(const ReportEnd& end);

    screen::CastRef device_;
    AnnouncedDevice where_;
    VisitHost host_;
    CastSession session_;
    CastLink link_;
    bool linked_ = false; // the session knows that the link is up
    AuthNonce nonce_{};
    TimeMs now_ = 0;
    std::vector<CastEvent> next_; // what an effect led to
    std::vector<ReportEnd> ends_;
};

} // namespace satellite::cast
