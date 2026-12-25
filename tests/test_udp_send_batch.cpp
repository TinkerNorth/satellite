// SPDX-License-Identifier: LGPL-3.0-or-later

#include "net/udp_send_batch.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <vector>

using namespace satellite::screen;

namespace {

void testEqualSizeRunAndShortTail() {
    const MediaAddress a{0x0100007FU, 5000};
    const MediaAddress b{0x0200007FU, 5000};
    const std::array<uint8_t, 1200> full{};
    const std::array<uint8_t, 400> tail{};
    const std::array<uint8_t, 1400> larger{};

    TEST("groups equal-size datagrams to the same destination plus one shorter final segment");
    const std::vector<OutgoingDatagram> run = {
        {a, full}, {a, full}, {a, full}, {a, tail}, {a, full},
    };
    const UdpSendRun batch = planUdpSendRun(run, 0, 32, 60000);
    EXPECT_EQ(batch.count, size_t{4});
    EXPECT_EQ(batch.segmentSize, size_t{1200});
    EXPECT_EQ(batch.totalBytes, size_t{4000});

    TEST("stops before a different destination or a larger datagram");
    const std::vector<OutgoingDatagram> mixed = {
        {a, full},
        {a, full},
        {b, full},
        {a, full},
    };
    const UdpSendRun destStop = planUdpSendRun(mixed, 0, 32, 60000);
    EXPECT_EQ(destStop.count, size_t{2});
    EXPECT_EQ(destStop.totalBytes, size_t{2400});

    const std::vector<OutgoingDatagram> growing = {{a, full}, {a, larger}};
    const UdpSendRun growStop = planUdpSendRun(growing, 0, 32, 60000);
    EXPECT_EQ(growStop.count, size_t{1});
    EXPECT_EQ(growStop.segmentSize, size_t{1200});
}

void testCapsAndEdgeCases() {
    const MediaAddress a{0x0100007FU, 5000};
    const std::array<uint8_t, 1200> full{};

    TEST("respects maxSegments and maxTotalBytes caps");
    std::array<OutgoingDatagram, 10> many{};
    many.fill(OutgoingDatagram{a, full});
    const UdpSendRun segCap = planUdpSendRun(many, 2, 4, 60000);
    EXPECT_EQ(segCap.count, size_t{4});
    EXPECT_EQ(segCap.totalBytes, size_t{4800});

    const UdpSendRun byteCap = planUdpSendRun(many, 0, 32, 3000);
    EXPECT_EQ(byteCap.count, size_t{2});
    EXPECT_EQ(byteCap.totalBytes, size_t{2400});

    TEST("empty datagram or out-of-range start returns count 0 or 1 safely");
    const std::vector<OutgoingDatagram> withEmpty = {{a, {}}, {a, full}};
    const UdpSendRun emptyFirst = planUdpSendRun(withEmpty, 0, 32, 60000);
    EXPECT_EQ(emptyFirst.count, size_t{0});

    const std::vector<OutgoingDatagram> emptySecond = {{a, full}, {a, {}}};
    const UdpSendRun stopBeforeEmpty = planUdpSendRun(emptySecond, 0, 32, 60000);
    EXPECT_EQ(stopBeforeEmpty.count, size_t{1});

    const UdpSendRun pastEnd = planUdpSendRun(many, 10, 32, 60000);
    EXPECT_EQ(pastEnd.count, size_t{0});
}

} // namespace

int main() {
    return satellite::test::runMain("udp_send_batch", [] {
        testEqualSizeRunAndShortTail();
        testCapsAndEdgeCases();
    });
}
