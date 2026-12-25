// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast port of a PC whose network is this process alone, for whoever tests it or what
// uses it.
#pragma once

#include "fake_cast_device.h"
#include "recorded_media.h"

#include "adapters/cast/cast_control.h"
#include "core/ipv4_util.h"

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace satellite::cast::test {

inline CastControlSetup loopbackSetup(CastAnchors anchors, uint16_t mdnsPort,
                                      std::shared_ptr<ICastMedia> media) {
    return {{[] { return std::vector<uint32_t>{parseIPv4Nbo("127.0.0.1")}; }, true, mdnsPort},
            std::move(anchors),
            "00112233445566778899aabbccddeeff",
            [] { return NOW; },
            std::move(media)};
}

} // namespace satellite::cast::test
