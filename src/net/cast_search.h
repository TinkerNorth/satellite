// SPDX-License-Identifier: LGPL-3.0-or-later

// The search for Cast devices: when this PC listens and asks at all. It does while somebody
// reads the list, or a picture is up, and at no other time. What is known is in
// net/cast_directory.h, and net/cast_querier.h has the socket. One thread drives it.
#pragma once

#include "core/cast/cast_clock.h"
#include "net/cast_directory.h"
#include "net/cast_querier.h"
#include "net/mdns_protocol.h"
#include "net/socket_wait.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace satellite::cast {

struct CastSearchSetup {
    // Where to ask, as addressesToAskOn gives it. It is looked at when a search begins, and
    // now and then while somebody waits for what it finds.
    std::function<std::vector<uint32_t>()> where;
    bool loopback = false; // a device on this PC itself counts
    uint16_t port = mdns::MULTICAST_PORT;
};

class CastSearcher {
  public:
    CastSearcher(CastSearchSetup setup, uint32_t seed);

    // Somebody reads the list: the search goes on for a few seconds more.
    void askedFor(TimeMs now);
    // `busy`: a picture is up, so it goes on without that.
    void goOn(TimeMs now, bool busy);
    TimeMs wakeAt() const;
    std::optional<net::SocketWatch> watch() const;

    bool isLooking() const noexcept { return querier_.isOpen(); }
    // The last question went nowhere: the system refused it, or the socket for it, or there
    // is no network.
    bool isBlocked() const noexcept { return blocked_; }
    std::vector<AnnouncedDevice> devices() const { return directory_.devices(); }

  private:
    void begin(TimeMs now);
    void end();
    void hear(TimeMs now);
    void ask(const std::vector<mdns::Packet>& questions);

    CastSearchSetup setup_;
    CastDirectory directory_;
    CastQuerier querier_;
    bool wanted_ = false;
    bool busy_ = false;
    bool blocked_ = false;
    TimeMs until_ = 0;      // somebody waits for it until then
    TimeMs lookedAt_ = 0;   // where to ask
    TimeMs tryAgainAt_ = 0; // after the socket was refused, or failed
};

} // namespace satellite::cast
