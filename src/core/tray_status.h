// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::tray {

inline constexpr const char* kMiddleDot = " \xC2\xB7 ";

// Win32's szTip without its closing zero, in the UTF-16 units it is counted in.
inline constexpr size_t TOOLTIP_UNITS = 127;

// Where the first `units` UTF-16 units of UTF-8 text end, never inside a character.
inline size_t endOfUnits(std::string_view text, size_t units) {
    const auto byteAt = [text](size_t at) { return static_cast<unsigned char>(text[at]); };
    size_t end = 0;
    while (end < text.size()) {
        const size_t takes = byteAt(end) >= 0xF0U ? 2 : 1;
        if (takes > units) break;
        units -= takes;
        end++;
        while (end < text.size() && (byteAt(end) & 0xC0U) == 0x80U) end++;
    }
    return end;
}

struct TrayStatusInput {
    bool listening = false;
    int activeControllers = 0;
    int maxControllers = MAX_BACKEND_CONTROLLERS;
    int udpPort = DEFAULT_UDP_PORT;
    int screenPort = DEFAULT_SCREEN_PORT;
    int clientPort = DEFAULT_CLIENT_PORT;
    int webPort = DEFAULT_WEB_PORT;
    std::vector<std::string> screenRows; // core/screen_sign.h's tooltipRows
    size_t pendingPairRequests = 0;
    bool updateReady = false;
    bool isFileUnread = false; // one of Satellite's own
    // Active screen / sound viewing device names for the tray sign and Linux
    // tray-less resident notification / Background portal status (D-93).
    std::string screenDevice;
    std::string soundDevice;
    // True while physical monitors are blanked for a virtual display session (D-95).
    bool physicalMonitorsBlanked = false;
};

inline bool trayHasDistinctSound(const TrayStatusInput& in) {
    return !in.soundDevice.empty() && in.soundDevice != in.screenDevice;
}

inline bool trayNeedsAttention(const TrayStatusInput& in) {
    return in.pendingPairRequests > 0 || in.updateReady || in.isFileUnread;
}

// Menu item label that stops screen and sound everywhere (D-93, Windows & Linux).
inline std::string formatTrayStopScreenLabel(const TrayStatusInput& in) {
    if (!in.screenDevice.empty()) return "Stop showing the screen";
    if (!in.soundDevice.empty()) return "Stop playing the sound";
    return {};
}

// Menu item label that restores blanked physical monitors immediately (D-95).
inline std::string formatTrayRestoreDisplaysLabel(const TrayStatusInput& in) {
    return in.physicalMonitorsBlanked ? "Restore physical displays" : std::string{};
}

// Status string passed to org.freedesktop.portal.Background SetStatus on Linux
// so GNOME Shell's Background Apps Quick Settings panel keeps a lasting sign.
inline std::string formatBackgroundPortalStatus(const TrayStatusInput& in) {
    const bool hasScreen = !in.screenDevice.empty();
    const bool hasSound = trayHasDistinctSound(in);
    if (hasScreen && hasSound) {
        return "Showing screen on " + in.screenDevice + kMiddleDot + "Playing sound on " +
               in.soundDevice;
    }
    if (hasScreen) return "Showing screen on " + in.screenDevice;
    if (hasSound) return "Playing sound on " + in.soundDevice;
    return {};
}

// Persistent resident notification summary on tray-less Linux desktops (D-93).
inline std::string formatResidentSignSummary(const TrayStatusInput& in) {
    const bool hasScreen = !in.screenDevice.empty();
    const bool hasSound = trayHasDistinctSound(in);
    if (hasScreen && hasSound) {
        return "Screen on " + in.screenDevice + kMiddleDot + "Sound on " + in.soundDevice;
    }
    if (hasScreen) return "Screen on " + in.screenDevice;
    if (hasSound) return "Sound on " + in.soundDevice;
    return {};
}

// Persistent resident notification body (also used for one-shot start alerts).
inline std::string formatResidentSignBody(const TrayStatusInput& in) {
    const bool hasScreen = !in.screenDevice.empty();
    const bool hasSound = trayHasDistinctSound(in);
    if (hasScreen && hasSound) {
        return in.screenDevice + " is showing this PC's screen" + kMiddleDot + in.soundDevice +
               " is playing this PC's sound";
    }
    if (hasScreen) return in.screenDevice + " is showing this PC's screen";
    if (hasSound) return in.soundDevice + " is playing this PC's sound";
    return {};
}

// Disabled top status row shared across Windows, macOS, and Linux trays:
//   Listening · 2 / 16 controllers
//   Listening · 1 / 16 controller
//   Listening · idle
//   Stopped
// With an optional pending-pairing suffix and active screen/sound sign (D-93).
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
    if (!in.screenDevice.empty()) {
        line += kMiddleDot;
        line += "Screen on " + in.screenDevice;
    }
    if (trayHasDistinctSound(in)) {
        line += kMiddleDot;
        line += "Sound on " + in.soundDevice;
    }
    return line;
}

// Live hover tooltip shared across Windows, macOS, and Linux trays:
//   Satellite · 2 / 16 · UDP :9876, Screen :9880, API :9443, Web :9877
//   Satellite · idle · UDP :9876, Screen :9880, API :9443, Web :9877
//   Satellite · Stopped · UDP :9876, Screen :9880, API :9443, Web :9877
//   Satellite · Screen on Living room TV · idle · UDP :9876, Screen :9880, ...
// The parts stand in the order of their weight; one that has no room is left out whole.
inline std::string formatTrayTooltip(const TrayStatusInput& in) {
    const int maxSlots = in.maxControllers > 0 ? in.maxControllers : MAX_BACKEND_CONTROLLERS;
    const int active = std::clamp(in.activeControllers, 0, maxSlots);
    std::string tip = "Satellite";
    const auto add = [&tip](const std::string& part) {
        const std::string longer = tip + kMiddleDot + part;
        if (endOfUnits(longer, TOOLTIP_UNITS) == longer.size()) tip = longer;
    };
    if (!in.screenRows.empty()) {
        for (const std::string& row : in.screenRows) add(row);
    } else {
        if (!in.screenDevice.empty()) add("Screen on " + in.screenDevice);
        if (trayHasDistinctSound(in)) add("Sound on " + in.soundDevice);
    }
    if (!in.listening) {
        add("Stopped");
    } else if (active <= 0) {
        add("idle");
    } else {
        add(std::to_string(active) + " / " + std::to_string(maxSlots));
    }
    if (in.pendingPairRequests > 0) add(std::to_string(in.pendingPairRequests) + " pairing");
    add("UDP :" + std::to_string(in.udpPort) + ", Screen :" + std::to_string(in.screenPort) +
        ", API :" + std::to_string(in.clientPort) + ", Web :" + std::to_string(in.webPort));
    return tip;
}

} // namespace satellite::tray
