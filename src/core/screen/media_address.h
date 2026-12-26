// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>

namespace satellite::screen {

struct MediaAddress {
    uint32_t ipv4 = 0; // network byte order, as the socket API has it
    uint16_t port = 0; // host byte order
    bool operator==(const MediaAddress&) const = default;
};

} // namespace satellite::screen
