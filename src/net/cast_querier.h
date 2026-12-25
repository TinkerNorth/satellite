// SPDX-License-Identifier: LGPL-3.0-or-later

// The socket of the search for Cast devices: it carries the questions of
// net/cast_directory.h to the mDNS group on several interfaces, and the group's answers
// back. It shares its port with this PC's own responder and with the system's.
#pragma once

#include "core/network_info.h"
#include "net/mdns_protocol.h"
#include "net/mdns_records.h"
#include "net/net_compat.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace satellite::cast {

// Where to ask, as addresses in network order: on the interface the operator chose, or on
// all when none is chosen or that one is not there; and with `loopback` on this PC itself.
std::vector<uint32_t> addressesToAskOn(const std::vector<LocalInterface>& there,
                                       const std::string& chosen, bool loopback);

class CastQuerier {
  public:
    // Another port than the network's is for tests, which must not hear the network.
    explicit CastQuerier(uint16_t port = mdns::MULTICAST_PORT);
    ~CastQuerier();
    CastQuerier(const CastQuerier&) = delete;
    CastQuerier& operator=(const CastQuerier&) = delete;

    // False when the port or the group is refused. `where`: addressesToAskOn's.
    bool open(const std::vector<uint32_t>& where);
    // The interfaces changed. True when one is new, which has not heard any question.
    bool moveTo(const std::vector<uint32_t>& where);
    void close();
    bool isOpen() const noexcept { return socket_ != INVALID_SOCKET; }
    SOCKET socket() const noexcept { return socket_; }

    // False when no interface took it.
    bool ask(const mdns::Packet& question) const;
    // The next datagram, without waiting, or nothing when none is left. It is empty when it
    // was not sent to the group: RFC 6762, section 11, takes answers only from the local
    // network, and what is sent to the group cannot come from any other.
    std::optional<std::span<const uint8_t>> hear();

  private:
    bool join(uint32_t address) const;
    void leave(uint32_t address) const;

    uint16_t port_;
    uint32_t group_;
    SOCKET socket_ = INVALID_SOCKET;
    std::vector<uint32_t> joined_;
    std::vector<uint8_t> buffer_;
    int errorsInARow_ = 0;
};

} // namespace satellite::cast
