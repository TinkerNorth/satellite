// SPDX-License-Identifier: LGPL-3.0-or-later

// Between the link to a Cast device and whoever sends the picture there. The receiver on the
// device offers a WebRTC session and this PC answers it, so the offer and what belongs to it
// go to the media side here, and its answer comes back the same way.
#pragma once

#include "core/cast/receiver_messages.h"
#include "core/screen/screen_director.h"

#include <cstdint>
#include <optional>
#include <string>

namespace satellite::cast {

struct OfferedStream {
    StreamOffer offer;
    bool sound = false;                          // is wanted now
    std::optional<ReceiverStatus::Size> display; // of the device, where it can say
    uint32_t ownAddress = 0; // this PC's, network order, where the device can reach it
    bool audioTrack = false; // negotiate m=audio track even when starting muted
};

// What the media side has to say, on any thread. It names the stream as the offer did: what
// comes for one that is over changes nothing.
class ICastAnswers {
  public:
    virtual ~ICastAnswers() = default;
    virtual void answer(screen::CastRef device, std::string stream, std::string sdp) = 0;
    virtual void addCandidate(screen::CastRef device, std::string stream,
                              IceCandidate candidate) = 0;
    // There is no way to the device, or none any more.
    virtual void loseStream(screen::CastRef device, std::string stream) = 0;
};

// Called on the thread that keeps the link to the device alive: a call returns at once.
class ICastMedia {
  public:
    virtual ~ICastMedia() = default;
    // Before anything else, and with null once nobody listens any more: when that returns, no
    // call of its is under way, and none comes.
    virtual void listen(ICastAnswers* answers) = 0;
    // It takes the place of one offered before.
    virtual void takeOffer(screen::CastRef device, const OfferedStream& stream) = 0;
    virtual void takeCandidate(screen::CastRef device, const StreamCandidate& candidate) = 0;
    virtual void setSound(screen::CastRef device, bool sound) = 0;
    virtual void drop(screen::CastRef device) = 0; // the stream offered last is over
};

} // namespace satellite::cast
