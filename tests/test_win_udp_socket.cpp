// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows-only test for UdpMediaSocket USO batching (or automatic fallback) and
// qWave setDestinations() lifecycle on loopback.
#include "net/udp_media_socket.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

class CountingLog final : public ILogPort {
  public:
    void logMsg(LogLevel, const std::string&, const std::string& msg) override {
        messages_.push_back(msg);
    }
    const std::vector<std::string>& messages() const { return messages_; }

  private:
    std::vector<std::string> messages_;
};

void testWindowsBatchSendAndQwaveDestinations() {
    TEST("Windows UdpMediaSocket sends equal-size runs + short tail intact over loopback");
    CountingLog log;
    UdpMediaSocket sender(&log);
    UdpMediaSocket receiver(&log);
    std::string err;
    EXPECT_TELLING(sender.open(0, err), "sender open failed: " << err);
    EXPECT_TELLING(receiver.open(0, err), "receiver open failed: " << err);

    const MediaAddress target{htonl(INADDR_LOOPBACK), receiver.port()};

    // Exercise qWave destination updates (add, repeat, clear) gracefully on loopback.
    const std::array<MediaAddress, 1> dests{target};
    sender.setDestinations(dests);
    sender.setDestinations(dests);
    sender.setDestinations({});
    sender.setDestinations(dests);

    constexpr size_t FULL_COUNT = 8;
    constexpr size_t FULL_SIZE = 1200;
    constexpr size_t TAIL_SIZE = 320;
    std::vector<std::vector<uint8_t>> payloads;
    payloads.reserve(FULL_COUNT + 1);
    for (size_t i = 0; i < FULL_COUNT; ++i) {
        std::vector<uint8_t> buf(FULL_SIZE, static_cast<uint8_t>(0x30U + i));
        buf[0] = static_cast<uint8_t>(i);
        payloads.push_back(std::move(buf));
    }
    std::vector<uint8_t> tail(TAIL_SIZE, 0xA5U);
    tail[0] = static_cast<uint8_t>(FULL_COUNT);
    payloads.push_back(std::move(tail));

    std::vector<OutgoingDatagram> batch;
    batch.reserve(payloads.size());
    for (const std::vector<uint8_t>& p : payloads) batch.push_back(OutgoingDatagram{target, p});

    const SendOutcome outcome = sender.send(batch);
    EXPECT_TELLING(outcome.taken == payloads.size() && outcome.failed == 0 && !outcome.full,
                   "taken=" << outcome.taken << " failed=" << outcome.failed
                            << " full=" << outcome.full);

    std::array<uint8_t, 2048> recvBuf{};
    for (size_t i = 0; i < payloads.size(); ++i) {
        IncomingDatagram incoming{};
        ReceiveOutcome rc = ReceiveOutcome::Nothing;
        for (int tries = 0; tries < 50 && rc == ReceiveOutcome::Nothing; ++tries) {
            rc = receiver.receive(recvBuf, incoming);
        }
        EXPECT_TELLING(rc == ReceiveOutcome::Datagram,
                       "packet " << i << " rc=" << static_cast<int>(rc));
        EXPECT_TELLING(incoming.bytes == payloads[i].size(),
                       "packet " << i << " got " << incoming.bytes << " expected "
                                 << payloads[i].size());
        if (incoming.bytes == payloads[i].size()) {
            EXPECT_TELLING(recvBuf[0] == payloads[i][0],
                           "packet " << i << " seq got " << static_cast<int>(recvBuf[0])
                                     << " expected " << static_cast<int>(payloads[i][0]));
            EXPECT_TELLING(recvBuf[incoming.bytes - 1] == payloads[i].back(),
                           "packet " << i << " last byte mismatch");
        }
    }

    sender.setDestinations({});
    sender.close();
    receiver.close();
}

} // namespace

int main() {
    if (!netInit()) return 1;
    const int rc = satellite::test::runMain("win_udp_socket",
                                            [] { testWindowsBatchSendAndQwaveDestinations(); });
    netShutdown();
    return rc;
}
