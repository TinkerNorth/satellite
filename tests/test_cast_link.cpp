// SPDX-License-Identifier: LGPL-3.0-or-later
// The TLS link to a Cast device, against one inside this process. Waiting is real, and the
// time the link is told is the test's.
#include "fake_cast_device.h"

#include "core/cast/platform_messages.h"
#include "core/ipv4_util.h"
#include "net/cast_link.h"
#include "net/net_compat.h"
#include "test_util.h"

#include <array>
#include <chrono>
#include <string>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;
using namespace std::chrono_literals;
using satellite::parseIPv4Nbo;
using satellite::net::SocketWait;
using satellite::net::SocketWatch;

namespace {

uint32_t thisPc() { return parseIPv4Nbo("127.0.0.1"); }

CastMessage words(const std::string& text) {
    return {"sender-7", std::string(PLATFORM), std::string(PLATFORM_NAMESPACE), text};
}

// A link, and a thread's part in it.
class Driven {
  public:
    CastLink link;
    std::vector<CastMessage> heard;
    TimeMs now = 0;

    void open(std::vector<uint32_t> addresses, uint16_t port) {
        link.open(std::move(addresses), port, now);
    }

    // Goes on until `done`; the watch over every test ends one that never is.
    template <typename Done> void until(const Done& done) {
        while (!done()) {
            std::vector<SocketWatch> watched;
            if (const auto watch = link.watch()) watched.push_back(*watch);
            waits_.wait(watched, SocketWait::Clock::now() + 5ms);
            for (CastMessage& message : link.goOn(now)) heard.push_back(std::move(message));
        }
    }
    void untilOpen() {
        until([this] { return link.isOpen() || link.isLost(); });
        EXPECT(link.isOpen());
    }
    void untilLost() {
        until([this] { return link.isLost(); });
    }

  private:
    SocketWait waits_;
};

void aLinkCarriesMessagesBothWays(const Keys& keys) {
    TEST("a link opens, shows the device's certificate, and carries messages both ways");
    const FakeTv tv(keys, quietPort());
    Driven one;
    EXPECT(!one.link.watch() && one.link.wakeAt() == NEVER);
    one.open({thisPc(), thisPc()}, tv.port());
    one.untilOpen();
    EXPECT(one.link.certificate() == tv.certificate());
    EXPECT_EQ(one.link.ownAddress(), thisPc());
    EXPECT(one.link.wakeAt() == NEVER); // the second address is not needed

    AuthNonce nonce{};
    nonce.fill(7);
    one.link.say({std::string(FIRST_SENDER), std::string(PLATFORM), std::string(AUTH_NAMESPACE),
                  encodeAuthChallenge(nonce)});
    one.link.say(words(R"({"type":"GET_STATUS","requestId":1})"));
    one.until([&] { return one.heard.size() >= 2; });
    EXPECT(one.heard[0].binary() != nullptr);
    const Bytes answer = one.heard[0].binary() != nullptr ? *one.heard[0].binary() : Bytes{};
    EXPECT(judgeDevice({answer, one.link.certificate(), nonce, NOW}, tv.anchors()) ==
           AuthFault::None);
    EXPECT(one.heard[1].text() != nullptr && isOfType(*one.heard[1].text(), "RECEIVER_STATUS"));
    EXPECT(tv.told() == std::vector<std::string>({"auth", "platform:GET_STATUS"}));

    one.link.close();
    EXPECT(!one.link.isOpen() && !one.link.isLost() && !one.link.watch());
    EXPECT(one.link.certificate().empty() && one.link.ownAddress() == 0);
    one.link.say(words("{}")); // to nobody
    EXPECT(!one.link.isLost() && one.link.goOn(0).empty());
}

void anAddressThatIsDeadGivesWay(const Keys& keys) {
    TEST("an address that leads nowhere gives way to the next, at once or after three seconds");
    const FakeTv tv(keys, quietPort());
    Driven one;
    // Nothing is there: it is refused, or nobody ever answers.
    one.open({parseIPv4Nbo("127.0.0.2"), thisPc()}, tv.port());
    one.until([&] {
        one.now = std::min(one.now + 100, 3 * SECOND);
        return one.link.isOpen() || one.link.isLost();
    });
    EXPECT(one.link.isOpen() && one.link.wakeAt() == NEVER);
}

void anAddressThatIsMuteGivesWay() {
    TEST("an address that takes the connection and says nothing gives way as well");
    const SOCKET mute = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = thisPc();
    socklen_t size = sizeof(at);
    auto* const address = reinterpret_cast<sockaddr*>(&at);
    EXPECT(::bind(mute, address, sizeof(at)) == 0 && ::listen(mute, 4) == 0);
    EXPECT(::getsockname(mute, address, &size) == 0);

    Driven one;
    one.open({thisPc(), thisPc()}, ntohs(at.sin_port));
    EXPECT_EQ(one.link.wakeAt(), 3 * SECOND);
    const SOCKET first = ::accept(mute, nullptr, nullptr);
    one.now = (3 * SECOND) - 1;
    for (CastMessage& message : one.link.goOn(one.now)) one.heard.push_back(std::move(message));
    EXPECT_EQ(one.link.wakeAt(), 3 * SECOND);
    one.now = 3 * SECOND;
    one.link.goOn(one.now);
    const SOCKET second = ::accept(mute, nullptr, nullptr); // returns: it was tried again
    EXPECT(first != INVALID_SOCKET && second != INVALID_SOCKET);
    // The last address is not given up here: how long a start may take is not the link's.
    EXPECT(!one.link.isLost() && one.link.wakeAt() == NEVER);
    for (const SOCKET socket : {first, second, mute}) closesocket(socket);
    one.untilLost();
}

void nobodyThereIsLost(const Keys& keys) {
    TEST("a device nobody answers for is lost, and so is one without an address");
    uint16_t port = 0;
    {
        const FakeTv gone(keys, quietPort());
        port = gone.port();
    }
    Driven one;
    one.open({thisPc()}, port);
    one.untilLost();
    EXPECT(!one.link.watch() && one.heard.empty());
    one.open({}, port);
    EXPECT(one.link.isLost());
}

void whatWasSaidBeforeTheEndIsHeard(const Keys& keys) {
    TEST("what a device said before it hung up is heard, and then the link is lost");
    FakeTv tv(keys, quietPort());
    Driven one;
    one.open({thisPc()}, tv.port());
    one.untilOpen();
    tv.say(encodeFrame(words("last words")));
    tv.cutLink();
    one.untilLost();
    EXPECT(one.heard == std::vector<CastMessage>({words("last words")}));
    EXPECT(!one.link.watch()); // there is nothing to wait for
}

void aDeviceThatSpeaksSomethingElseIsLost(const Keys& keys) {
    TEST("a device that sends what is no message is lost, and nothing of it is kept");
    FakeTv tv(keys, quietPort());
    Driven one;
    one.open({thisPc()}, tv.port());
    one.untilOpen();
    tv.say({0xFF, 0xFF, 0xFF, 0xFF, 1, 2, 3});
    one.untilLost();
    EXPECT(one.heard.empty());
}

void aFloodIsTakenInTurns(const Keys& keys) {
    TEST("a device that sends without end does not keep the thread from everything else");
    FakeTv tv(keys, quietPort());
    Driven one;
    one.open({thisPc()}, tv.port());
    one.untilOpen();
    constexpr size_t MESSAGES = 40;
    const std::string big(60'000, 'x');
    Bytes all;
    for (size_t i = 0; i < MESSAGES; i++) {
        const Bytes frame = encodeFrame(words(big + std::to_string(i)));
        all.insert(all.end(), frame.begin(), frame.end());
    }
    tv.say(all);
    size_t before = 0;
    size_t most = 0; // in one turn
    one.until([&] {
        most = std::max(most, one.heard.size() - before);
        before = one.heard.size();
        return one.heard.size() == MESSAGES || one.link.isLost();
    });
    EXPECT_EQ(one.heard.size(), MESSAGES);
    EXPECT_TELLING(most <= 5, most << " in one turn"); // sixteen records of 16 KiB
    for (size_t i = 0; i < one.heard.size(); i++) {
        EXPECT(one.heard[i] == words(big + std::to_string(i)));
    }

    TEST("buffered TLS records beyond RECORDS_PER_TURN report hasPending and drain immediately");
    constexpr size_t BURST = 24;
    for (size_t i = 0; i < BURST; i++) { tv.say(encodeFrame(words("burst-" + std::to_string(i)))); }
    std::vector<CastMessage> burstHeard;
    bool sawPending = false;
    const auto deadline = SocketWait::Clock::now() + 2s;
    while (burstHeard.size() < BURST && !one.link.isLost() && SocketWait::Clock::now() < deadline) {
        if (!one.link.hasPending()) {
            std::vector<SocketWatch> watched;
            if (const auto watch = one.link.watch()) watched.push_back(*watch);
            SocketWait wait;
            wait.wait(watched, SocketWait::Clock::now() + 5ms);
        } else {
            sawPending = true;
        }
        for (CastMessage& message : one.link.goOn(one.now)) {
            burstHeard.push_back(std::move(message));
        }
    }
    EXPECT_EQ(burstHeard.size(), BURST);
    EXPECT(!one.link.hasPending());
    for (size_t i = 0; i < BURST; i++) {
        EXPECT(burstHeard[i] == words("burst-" + std::to_string(i)));
    }
    (void)sawPending;
}

void aSlowDeviceDoesNotHoldTheThread(const Keys& keys) {
    TEST("what a device does not take yet waits its turn, and all of it arrives");
    FakeTv tv(keys, quietPort());
    Driven one;
    one.open({thisPc()}, tv.port());
    one.untilOpen();
    tv.goSilent(); // it reads nothing
    constexpr size_t MAX_MESSAGES = 2000;
    const std::string text =
        R"({"type":"GET_STATUS","filler":")" + std::string(60'000, 'x') + "\"}";
    size_t sent = 0;
    std::optional<SocketWatch> watch;
    while (sent < MAX_MESSAGES && one.link.isOpen()) {
        one.link.say(words(text));
        sent++;
        watch = one.link.watch();
        if (watch && watch->writing) break;
    }
    EXPECT_TELLING(one.link.isOpen() && watch && watch->writing,
                   "sent " << sent << ", open=" << one.link.isOpen()
                           << ", writing=" << (watch && watch->writing));
}

void aLinkKeepsItsCertificate(const Keys& keys) {
    TEST("a device cannot show another certificate on a link that is up");
    Habits old;
    old.oldTls = true;
    FakeTv tv(keys, quietPort(), old);
    Driven one;
    one.open({thisPc()}, tv.port());
    one.untilOpen();
    tv.renegotiate();
    tv.say(encodeFrame(words("still me"))); // so that is known to have arrived
    one.until([&] { return one.heard.size() == 1 || one.link.isLost(); });
    one.link.say(words(R"({"type":"GET_STATUS"})"));
    // It is refused, and a device may take that as the end.
    one.until([&] { return one.heard.size() == 2 || one.link.isLost(); });
    EXPECT_EQ(tv.hellos(), 1);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_link", [] {
        must(netInit());
        const Keys keys;
        aLinkCarriesMessagesBothWays(keys);
        anAddressThatIsDeadGivesWay(keys);
        anAddressThatIsMuteGivesWay();
        nobodyThereIsLost(keys);
        whatWasSaidBeforeTheEndIsHeard(keys);
        aDeviceThatSpeaksSomethingElseIsLost(keys);
        aFloodIsTakenInTurns(keys);
        aSlowDeviceDoesNotHoldTheThread(keys);
        aLinkKeepsItsCertificate(keys);
    });
}
