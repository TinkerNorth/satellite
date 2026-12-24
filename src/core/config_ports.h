// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

namespace satellite {

// The unprivileged port range; anything else is refused, never clamped.
inline constexpr long UDP_PORT_MIN = 1024;
inline constexpr long UDP_PORT_MAX = 65535;

inline bool isUnprivilegedPort(long port) { return port >= UDP_PORT_MIN && port <= UDP_PORT_MAX; }

// The ports the media lane may never take, `udpPort` aside: the ones another
// listener here binds, and the pairing port old clients may still dial.
inline bool isPortReservedFromScreen(const Config& cfg, long port) {
    return port == cfg.webPort || port == cfg.discPort || port == DEFAULT_CLIENT_PORT ||
           port == MDNS_PORT || port == RETIRED_PAIRING_PORT;
}

// A config written before the media lane existed may already hold its default
// port as the UDP port. The operator chose that one, so the screen port moves:
// to the next free number up.
inline void settleScreenPort(Config& cfg) {
    const auto taken = [&cfg](int port) {
        return port == cfg.udpPort || isPortReservedFromScreen(cfg, port);
    };
    while (taken(cfg.screenPort)) {
        cfg.screenPort = cfg.screenPort >= UDP_PORT_MAX ? DEFAULT_SCREEN_PORT : cfg.screenPort + 1;
    }
}

} // namespace satellite
