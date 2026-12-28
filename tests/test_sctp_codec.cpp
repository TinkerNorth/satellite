// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/sctp_codec.h"
#include "test_util.h"

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace satellite::cast;

static void test_rfc4960_crc32c_golden_vector() {
    TEST("sctp_codec: RFC 4960 Castagnoli CRC-32C of '123456789' == 0xE3069283 (NOT IEEE "
         "0xCBF43926)");
    const std::string input = "123456789";
    const uint32_t crc = crc32c(reinterpret_cast<const uint8_t*>(input.data()), input.size());
    EXPECT_EQ(crc, 0xE3069283U);
    EXPECT(crc != 0xCBF43926U);
}

static void test_sctp_handshake_and_meta_datachannel() {
    TEST("sctp_codec: 4-way INIT handshake, DCEP 'meta' open, and JSON ping/pong exchange");
    SctpConfig clientCfg;
    clientCfg.localPort = 5000U;
    clientCfg.remotePort = 5000U;
    clientCfg.localInitiateTag = 0x11112222U;
    clientCfg.localInitialTsn = 1000U;

    SctpConfig serverCfg;
    serverCfg.localPort = 5000U;
    serverCfg.remotePort = 5000U;
    serverCfg.localInitiateTag = 0x33334444U;
    serverCfg.localInitialTsn = 2000U;

    auto client = std::make_unique<SctpAssociation>(clientCfg);
    auto server = std::make_unique<SctpAssociation>(serverCfg);

    const auto pump = [&](uint64_t nowUs) {
        SctpDatagram pkt;
        for (int round = 0; round < 16; ++round) {
            bool moved = false;
            while (client->pollOutboundPacket(nowUs, pkt)) {
                EXPECT(verifySctpChecksum(pkt.data.data(), pkt.length));
                EXPECT(server->onInboundPacket(pkt.data.data(), pkt.length, nowUs));
                moved = true;
            }
            while (server->pollOutboundPacket(nowUs, pkt)) {
                EXPECT(verifySctpChecksum(pkt.data.data(), pkt.length));
                EXPECT(client->onInboundPacket(pkt.data.data(), pkt.length, nowUs));
                moved = true;
            }
            if (!moved) break;
        }
    };

    EXPECT(client->initiate(1000ULL));
    pump(1000ULL);
    EXPECT_EQ(client->state(), SctpState::Established);
    EXPECT_EQ(server->state(), SctpState::Established);

    // Open 'meta' DataChannel via RFC 8832 DCEP.
    EXPECT(client->openDataChannel(0U, "meta", DCEP_CH_RELIABLE_ORDERED, 0U, 0U, 2000ULL));
    pump(2000ULL);
    const SctpDataChannel* serverMeta = server->findChannelByLabel("meta");
    EXPECT(serverMeta != nullptr);
    if (serverMeta != nullptr) EXPECT(serverMeta->open);

    // Exchange JSON ping -> pong on 'meta' stream 0.
    const std::string ping = R"({"t":"ping","id":7})";
    EXPECT(client->sendMessage(0U, SCTP_PPID_STRING, reinterpret_cast<const uint8_t*>(ping.data()),
                               ping.size(), 3000ULL));
    pump(3000ULL);
    SctpMessageMeta meta{};
    std::array<uint8_t, 512> buf{};
    size_t len = 0U;
    EXPECT(server->pollInboundMessage(meta, buf.data(), buf.size(), len));
    EXPECT_EQ(meta.streamId, 0U);
    EXPECT_EQ(meta.ppid, SCTP_PPID_STRING);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), len), ping);

    const std::string pong = R"({"t":"pong","id":7,"senderNowMs":12345})";
    EXPECT(server->sendMessage(0U, SCTP_PPID_STRING, reinterpret_cast<const uint8_t*>(pong.data()),
                               pong.size(), 4000ULL));
    pump(4000ULL);
    EXPECT(client->pollInboundMessage(meta, buf.data(), buf.size(), len));
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), len), pong);
}

int main() {
    return satellite::test::runMain("test_sctp_codec", []() {
        test_rfc4960_crc32c_golden_vector();
        test_sctp_handshake_and_meta_datachannel();
    });
}
