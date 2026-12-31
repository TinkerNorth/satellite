// SPDX-License-Identifier: LGPL-3.0-or-later
// The media lane's socket on loopback, and what it makes of each answer the system can give: a
// batch goes as one call where the system takes one, and a full system is said to be full.
#include "hermetic.h"
#include "net/udp_media_socket.h"
#include "screen_lane_viewer.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;

namespace {

#ifdef _WIN32
constexpr int SYSTEM_IS_FULL = WSAEWOULDBLOCK;
constexpr int NO_BUFFERS = WSAENOBUFS;
constexpr int NOT_TAKEN = WSAEINVAL;
#else
constexpr int SYSTEM_IS_FULL = EAGAIN;
constexpr int NO_BUFFERS = ENOBUFS;
constexpr int NOT_TAKEN = EINVAL;
#endif

void openAnywhere(UdpMediaSocket& socket) {
    std::string error;
    EXPECT_TELLING(socket.open(0, error), error);
}

// Datagrams of one size and a shorter last one: a run that can go as one batch.
struct Run {
    std::vector<Bytes> payloads;
    std::vector<OutgoingDatagram> datagrams;

    Run(size_t count, uint16_t port) {
        for (size_t i = 0; i < count; ++i) {
            payloads.emplace_back(i + 1 == count && count > 1 ? 320 : 1'200,
                                  static_cast<uint8_t>(i));
        }
        for (const Bytes& payload : payloads) datagrams.push_back({loopback(port), payload});
    }
};

void expectWhole(const TestSocket& receiver, const Run& run, size_t from = 0) {
    for (size_t i = from; i < run.payloads.size(); ++i) {
        const std::optional<Bytes> got = receiver.receive(2'000);
        EXPECT_TELLING(got && *got == run.payloads[i], "datagram " << i);
    }
}

void testPortIsItsOwn() {
    TEST("the lane's port is its own: no other socket takes it, on any address");
    UdpMediaSocket ours;
    openAnywhere(ours);
#ifdef _WIN32
    EXPECT(satellite::test::askedAlone(ours.port())); // or a socket that asks for reuse takes it
#endif
    for (const uint32_t address : {uint32_t{INADDR_LOOPBACK}, uint32_t{INADDR_ANY}}) {
        const SOCKET other = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(address);
        to.sin_port = htons(ours.port());
        EXPECT(bind(other, reinterpret_cast<sockaddr*>(&to), sizeof(to)) != 0);
        closesocket(other);
    }

    TEST("and a port somebody holds on one address is taken, and said to be");
    const TestSocket squatter;
    UdpMediaSocket late;
    std::string error;
    EXPECT_TELLING(!late.open(squatter.port(), error), "opened " << late.port());
    EXPECT(error.starts_with("bind failed with error "));
}

void testRunArrives() {
    TEST("a run arrives whole and in order, as a batch or one by one");
    UdpMediaSocket ours;
    openAnywhere(ours);
    const TestSocket receiver;
    const Run run(9, receiver.port());
    ours.setDestinations(std::array{loopback(receiver.port())}); // marks them, where a system can
    const SendOutcome out = ours.send(run.datagrams);
    EXPECT(out.taken == 9 && out.failed == 0 && !out.full);
    expectWhole(receiver, run);
    ours.setDestinations({});
}

void testNeverBlocks() {
    TEST("with little room and nobody reading it is offered far more, and never blocks");
    UdpMediaSocket ours;
    openAnywhere(ours);
    EXPECT(ours.sendBufferBytes() >= size_t{128} * 1024);
    ours.setSendBuffer(size_t{8} * 1024);
    EXPECT_TELLING(ours.sendBufferBytes() < size_t{128} * 1024, ours.sendBufferBytes());
    const TestSocket deaf;
    const Run run(32, deaf.port());
    auto longest = SteadyClock::duration::zero();
    for (int i = 0; i < 100; i++) {
        const auto from = SteadyClock::now();
        ours.send(run.datagrams);
        longest = std::max(longest, SteadyClock::now() - from);
    }
    EXPECT(longest < 1s);
    EXPECT(waitUntil([&] { return ours.waitForRoom(100ms); }));
    EXPECT(!ours.send(std::span(run.datagrams).first(1)).full);
}

// A run of one is a call of its own; a longer one is a batch, where the system takes those.
void testFullSystem(size_t count) {
    TEST("a full system is said to be, and what it did not take is not counted");
    UdpMediaSocket ours;
    openAnywhere(ours);
    const TestSocket receiver;
    const Run run(count, receiver.port());
    satellite::test::refuseNextSend(SYSTEM_IS_FULL);
    const SendOutcome full = ours.send(run.datagrams);
    EXPECT(full.full && full.taken == 0 && full.failed == 0);
    EXPECT(ours.waitForRoom(1s)); // there is room at once: the system says when

    TEST(
        "out of buffers, no system says when there is room: a short wait, or none if none is left");
    satellite::test::refuseNextSend(NO_BUFFERS);
    EXPECT(ours.send(run.datagrams).full);
    EXPECT(!ours.waitForRoom(0us));
    satellite::test::refuseNextSend(NO_BUFFERS);
    EXPECT(ours.send(run.datagrams).full);
    EXPECT(ours.waitForRoom(1s));

    TEST("and then the whole run goes");
    const SendOutcome after = ours.send(run.datagrams);
    EXPECT(!after.full && after.taken == count && after.failed == 0);
    expectWhole(receiver, run);
}

void testDatagramThatFails() {
    TEST("a datagram the system will not take is counted, and holds up none behind it");
    UdpMediaSocket ours;
    openAnywhere(ours);
    const TestSocket receiver;
    const Run run(1, receiver.port());
    satellite::test::refuseNextSend(NOT_TAKEN);
    const SendOutcome out = ours.send(run.datagrams);
    EXPECT(!out.full && out.taken == 1 && out.failed == 1);
    EXPECT(ours.send(run.datagrams).failed == 0);
    expectWhole(receiver, run);
}

void testBatchThatFails() {
    TEST("a batch the system will not take goes one by one, and so do those after it");
    UdpMediaSocket ours;
    openAnywhere(ours);
    const TestSocket receiver;
    const Run run(9, receiver.port());
    satellite::test::refuseNextSend(NOT_TAKEN);
#ifdef __APPLE__
    const size_t lost = 1; // it has no batches: the first datagram is the one that fails
#else
    const size_t lost = 0;
#endif
    for (int i = 0; i < 2; ++i) {
        const SendOutcome out = ours.send(run.datagrams);
        EXPECT(!out.full && out.taken == 9);
        EXPECT_EQ(out.failed, i == 0 ? lost : 0);
        expectWhole(receiver, run, i == 0 ? lost : 0);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_udp_media_socket", [] {
        EXPECT(netInit());
        testPortIsItsOwn();
        testRunArrives();
        testNeverBlocks();
        testFullSystem(1);
        testFullSystem(9);
        testDatagramThatFails();
        testBatchThatFails();
    });
}
