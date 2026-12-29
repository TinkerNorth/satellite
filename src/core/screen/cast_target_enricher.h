// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core Cast device capability-tier classification and Native Dish TV vs Cast
// IPv4 deduplication enrichment. Zero OS headers, zero locks, zero SessionService dep.
#pragma once

#include "core/catalog.h"
#include "core/screen/cast_port.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

struct ActiveSessionEndpoint {
    std::string deviceId;
    std::string deviceName;
    std::string clientIP;
};

std::string classifyCastTier(std::string_view model);

void enrichCastDevices(std::vector<CastDevice>& devices,
                       std::span<const ActiveSessionEndpoint> activeSessions,
                       std::span<const PairedDevice> paired);

} // namespace satellite::screen
