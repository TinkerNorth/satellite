// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core hook seam allowing an optional clean-room GameStream/Sunshine-compatible
// LAN host module (src/gamestream/) to integrate with Satellite's lifecycle, config,
// mDNS advertisement, and admin dashboard without coupling core/net to it.
#pragma once

#include <cstdint>
#include <string>

namespace satellite {

struct GameStreamStatus {
    bool compiled = false;
    bool enabled = false;
    bool running = false;
    uint16_t httpPort = 47989;
    uint16_t httpsPort = 47984;
    uint32_t pairedClients = 0;
    uint32_t activeSessions = 0;
    std::string lastError;
};

class IGameStreamHostPort {
  public:
    virtual ~IGameStreamHostPort() = default;

    virtual bool start(uint16_t httpPort, bool allowDoubleRefresh) = 0;
    virtual void stop() = 0;
    virtual GameStreamStatus status() const = 0;
    virtual bool submitPin(const std::string& pin) = 0;
};

} // namespace satellite
