// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

#include <algorithm>
#include <cstddef>
#include <string>

namespace satellite::tray {

inline constexpr const char* kMiddleDot = " \xC2\xB7 ";

struct TrayStatusInput {
    bool listening = false;
    int activeControllers = 0;
    int maxControllers = MAX_BACKEND_CONTROLLERS;
    int udpPort = DEFAULT_UDP_PORT;
    int clientPort = DEFAULT_CLIENT_PORT;
    int webPort = DEFAULT_WEB_PORT;
    size_t pendingPairRequests = 0;
    bool updateReady = false;
};

inline bool trayNeedsAttention(const TrayStatusInput& in) {
    return in.pendingPairRequests > 0 || in.updateReady;
}

// Disabled top status row shared across Windows, macOS, and Linux trays:
//   Listening · 2 / 16 controllers
//   Listening · 1 / 16 controller
//   Listening · idle
//   Stopped
// With an optional pending-pairing suffix when a Path B request is waiting.
inline std::string formatTrayStatusLine(const TrayStatusInput& in) {
    std::string line;
    if (!in.listening) {
        line = "Stopped";
    } else {
        const int maxSlots = in.maxControllers > 0 ? in.maxControllers : MAX_BACKEND_CONTROLLERS;
        const int active = std::clamp(in.activeControllers, 0, maxSlots);
        line = "Listening";
        line += kMiddleDot;
        if (active <= 0) {
            line += "idle";
        } else {
            line += std::to_string(active) + " / " + std::to_string(maxSlots) +
                    (active == 1 ? " controller" : " controllers");
        }
    }
    if (in.pendingPairRequests == 1) {
        line += kMiddleDot;
        line += "1 pairing request";
    } else if (in.pendingPairRequests > 1) {
        line += kMiddleDot;
        line += std::to_string(in.pendingPairRequests) + " pairing requests";
    }
    return line;
}

// Live hover tooltip shared across Windows, macOS, and Linux trays:
//   Satellite · 2 / 16 · UDP :9876, API :9443, Web :9877
//   Satellite · idle · UDP :9876, API :9443, Web :9877
//   Satellite · Stopped · UDP :9876, API :9443, Web :9877
inline std::string formatTrayTooltip(const TrayStatusInput& in) {
    const int maxSlots = in.maxControllers > 0 ? in.maxControllers : MAX_BACKEND_CONTROLLERS;
    const int active = std::clamp(in.activeControllers, 0, maxSlots);
    std::string tip = "Satellite";
    tip += kMiddleDot;
    if (!in.listening) {
        tip += "Stopped";
    } else if (active <= 0) {
        tip += "idle";
    } else {
        tip += std::to_string(active) + " / " + std::to_string(maxSlots);
    }
    if (in.pendingPairRequests > 0) {
        tip += kMiddleDot;
        tip += std::to_string(in.pendingPairRequests) + " pairing";
    }
    tip += kMiddleDot;
    tip += "UDP :" + std::to_string(in.udpPort) + ", API :" + std::to_string(in.clientPort) +
           ", Web :" + std::to_string(in.webPort);
    return tip;
}

} // namespace satellite::tray
