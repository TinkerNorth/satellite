// SPDX-License-Identifier: LGPL-3.0-or-later
// net/net_compat.h on loopback: whether a port is held.
#include "hermetic.h"
#include "net/net_compat.h"
#include "net/udp_media_socket.h"
#include "screen_lane_viewer.h"
#include "test_util.h"

#include <cstdint>
#include <string>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

void expectHeld(uint16_t port) {
    EXPECT_TELLING(netUdpPortIsHeld(port), "taking it gave error " << netTryUdpPort(port));
#ifdef _WIN32
    EXPECT(satellite::test::askedAlone(port)); // or one held on another address looks free
#endif
}

void testPortIsHeld() {
    TEST("a port is said to be held, whoever holds it and however, until it is let go");
    const TestSocket onOneAddress;
    expectHeld(onOneAddress.port());

    const SOCKET shared = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const int on = 1;
    setsockopt(shared, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in any{};
    any.sin_family = AF_INET;
    socklen_t length = sizeof(any);
    EXPECT(bind(shared, reinterpret_cast<sockaddr*>(&any), sizeof(any)) == 0);
    EXPECT(getsockname(shared, reinterpret_cast<sockaddr*>(&any), &length) == 0);
    expectHeld(ntohs(any.sin_port));
    closesocket(shared);

    UdpMediaSocket alone;
    std::string error;
    EXPECT(alone.open(0, error));
    const uint16_t port = alone.port();
    expectHeld(port);
    alone.close();
    EXPECT_TELLING(!netUdpPortIsHeld(port), "taking it gave error " << netTryUdpPort(port));
    EXPECT_TELLING(alone.open(port, error), error); // the looks kept nothing
}

} // namespace

int main() {
    return satellite::test::runMain("test_net_compat", [] {
        EXPECT(netInit());
        testPortIsHeld();
    });
}
