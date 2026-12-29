// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/cast_target_enricher.h"

#include "core/ipv4_util.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <utility>

namespace satellite::screen {

std::string classifyCastTier(std::string_view model) {
    std::string lower(model);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("google tv") != std::string::npos ||
        lower.find("android tv") != std::string::npos ||
        lower.find("shield") != std::string::npos || lower.find("bravia") != std::string::npos ||
        lower.find("chromecast hd") != std::string::npos) {
        return "android-tv";
    }
    if (lower.find("audio") != std::string::npos || lower.find("nest mini") != std::string::npos ||
        lower.find("home mini") != std::string::npos) {
        return "audio-only";
    }
    return "cast-os";
}

void enrichCastDevices(std::vector<CastDevice>& devices,
                       std::span<const ActiveSessionEndpoint> activeSessions,
                       std::span<const PairedDevice> paired) {
    for (CastDevice& dev : devices) {
        dev.capabilityTier = classifyCastTier(dev.model);
        dev.nativeDish.reset();

        for (const ActiveSessionEndpoint& conn : activeSessions) {
            const uint32_t connIp = parseIPv4Nbo(conn.clientIP);
            if (connIp == 0U) { continue; }
            if (std::find(dev.addresses.begin(), dev.addresses.end(), connIp) ==
                dev.addresses.end()) {
                continue;
            }
            CastNativeMatch match;
            match.deviceId = conn.deviceId;
            match.name = conn.deviceName;
            match.online = true;
            for (const PairedDevice& pd : paired) {
                if (pd.id == conn.deviceId) {
                    match.platform = pd.platform;
                    if (!pd.name.empty()) { match.name = pd.name; }
                    break;
                }
            }
            dev.nativeDish = std::move(match);
            break;
        }
        if (dev.nativeDish) { continue; }

        for (const PairedDevice& pd : paired) {
            const uint32_t lastIp = parseIPv4Nbo(pd.lastIP);
            if (lastIp == 0U) { continue; }
            if (std::find(dev.addresses.begin(), dev.addresses.end(), lastIp) ==
                dev.addresses.end()) {
                continue;
            }
            CastNativeMatch match;
            match.deviceId = pd.id;
            match.name = pd.name;
            match.online = false;
            match.platform = pd.platform;
            dev.nativeDish = std::move(match);
            break;
        }
    }
}

} // namespace satellite::screen
