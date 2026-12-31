// SPDX-License-Identifier: LGPL-3.0-or-later
// A socket and an address, for a test that wants no more of the network than that.
#pragma once

#include "net/net_compat.h"

#include <cstdint>

namespace satellite::test {

inline sockaddr_in at(const char* address, uint16_t port) {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    inet_pton(AF_INET, address, &out.sin_addr);
    return out;
}

inline SOCKET datagrams() { return socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); }

} // namespace satellite::test
