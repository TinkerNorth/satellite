// SPDX-License-Identifier: LGPL-3.0-or-later
// The search's socket, on this PC alone and on a port of its own: nothing here is said to
// the network, or heard from it.
#include "core/ipv4_util.h"
#include "net/cast_querier.h"
#include "net/socket_wait.h"
#include "test_util.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace satellite::net;
using satellite::cast::addressesToAskOn;
using satellite::cast::CastQuerier;
using namespace std::chrono_literals;
using satellite::formatIPv4Nbo;
using satellite::parseIPv4Nbo;

namespace {

uint32_t thisPc() { return parseIPv4Nbo("127.0.0.1"); }

int lastError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

uint16_t freePort() {
    const SOCKET probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = thisPc();
    socklen_t size = sizeof(at);
    auto* const address = reinterpret_cast<sockaddr*>(&at);
    EXPECT_TELLING(::bind(probe, address, sizeof(at)) == 0, "error " << lastError());
    EXPECT(::getsockname(probe, address, &size) == 0);
    closesocket(probe);
    return ntohs(at.sin_port);
}

// Says one thing on this PC alone, to the group or to one address.
void say(const std::string& what, const char* to, uint16_t port) {
    const SOCKET speaker = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    in_addr from{};
    from.s_addr = thisPc();
    EXPECT(::setsockopt(speaker, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&from),
                        sizeof(from)) == 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = parseIPv4Nbo(to);
    at.sin_port = htons(port);
    const auto sent = ::sendto(speaker, what.data(), static_cast<int>(what.size()), 0,
                               reinterpret_cast<const sockaddr*>(&at), sizeof(at));
    EXPECT_TELLING(sent == static_cast<int>(what.size()), "to " << to << ": error " << lastError());
    closesocket(speaker);
}

// The next thing that is heard, in time.
std::optional<std::string> heardBy(CastQuerier& querier, SocketWait& waits,
                                   std::chrono::milliseconds within) {
    const auto until = SocketWait::Clock::now() + within;
    while (SocketWait::Clock::now() < until) {
        if (const auto packet = querier.hear()) return std::string(packet->begin(), packet->end());
        std::array<SocketWatch, 1> watched = {SocketWatch{querier.socket()}};
        waits.wait(watched, until);
    }
    return std::nullopt;
}

struct WhereRow {
    const char* what;
    const char* chosen;
    bool loopback;
    std::vector<std::string> expected;
};

void theSearchAsksOnTheRightInterfaces() {
    TEST("it asks on the interface the operator chose, or on all, and on this PC only if allowed");
    const std::vector<LocalInterface> there = {
        {"en0", "192.0.2.10", "", true, false},   {"en7", "198.51.100.4", "", true, false},
        {"en7", "198.51.100.5", "", true, false}, {"bridge0", "192.0.2.10", "", false, false},
        {"broken", "", "", true, false},
    };
    const std::vector<WhereRow> rows = {
        {"none is chosen", "", false, {"192.0.2.10", "198.51.100.4", "198.51.100.5"}},
        {"one is chosen", "en0", false, {"192.0.2.10"}},
        {"one with two addresses", "en7", false, {"198.51.100.4", "198.51.100.5"}},
        {"the chosen one is gone", "en3", false, {"192.0.2.10", "198.51.100.4", "198.51.100.5"}},
        {"it has no address", "broken", false, {"192.0.2.10", "198.51.100.4", "198.51.100.5"}},
        {"a development build", "en0", true, {"192.0.2.10", "127.0.0.1"}},
    };
    for (const WhereRow& row : rows) {
        std::vector<std::string> did;
        for (const uint32_t one : addressesToAskOn(there, row.chosen, row.loopback)) {
            did.push_back(formatIPv4Nbo(one));
        }
        EXPECT_TELLING(did == row.expected, row.what << ": " << did.size() << " addresses");
    }
    EXPECT(addressesToAskOn({}, "", false).empty());
}

void whatTheGroupHearsIsHeard() {
    TEST("what is said to the group is heard, and what is sent to this PC alone is not");
    const uint16_t port = freePort();
    CastQuerier querier(port);
    SocketWait waits;
    EXPECT_TELLING(querier.open({thisPc()}), "error " << lastError());
    say("for you alone", "127.0.0.1", port);
    say("for everybody", mdns::MULTICAST_GROUP_V4, port);
    std::optional<std::string> heard = heardBy(querier, waits, 60s);
    // The first is taken off the socket, and nothing is said of it.
    while (heard && heard->empty()) heard = heardBy(querier, waits, 60s);
    EXPECT_TELLING(heard == "for everybody", "\"" << heard.value_or("nothing") << "\"");
    EXPECT(!querier.hear());
}

void whatItAsksReachesTheGroup() {
    TEST("a question reaches everybody in the group, this PC's own programs included");
    const uint16_t port = freePort();
    CastQuerier asks(port);
    CastQuerier listens(port);
    SocketWait waits;
    EXPECT(asks.open({thisPc()}) && listens.open({thisPc()}));
    const std::string question = "who is there?";
    asks.ask(mdns::Packet(question.begin(), question.end()));
    EXPECT_EQ(heardBy(listens, waits, 60s).value_or("nothing"), question);
    EXPECT_EQ(heardBy(asks, waits, 60s).value_or("nothing"), question);
}

void aQuestionThatGoesNowhereIsTold() {
    TEST("a question is told to have gone out only when an interface took it");
    CastQuerier querier(freePort());
    const mdns::Packet question = {'?'};
    EXPECT(querier.open({thisPc()}));
    EXPECT(querier.ask(question));
    constexpr size_t MORE_THAN_A_DATAGRAM_HOLDS = 70'000;
    EXPECT(!querier.ask(mdns::Packet(MORE_THAN_A_DATAGRAM_HOLDS))); // the system refuses it
    querier.moveTo({});
    EXPECT(!querier.ask(question)); // there is none
}

void aPacketThatIsTooLongIsNotRead() {
    TEST("a packet longer than any may be is left out, not cut");
    const uint16_t port = freePort();
    CastQuerier querier(port);
    SocketWait waits;
    EXPECT(querier.open({thisPc()}));
    say(std::string(9001, 'x'), mdns::MULTICAST_GROUP_V4, port);
    say(std::string(9000, 'y'), mdns::MULTICAST_GROUP_V4, port);
    std::optional<std::string> heard = heardBy(querier, waits, 60s);
    while (heard && heard->empty()) heard = heardBy(querier, waits, 60s);
    EXPECT_TELLING(heard == std::string(9000, 'y'), heard.value_or("").size() << " bytes");
}

void interfacesComeAndGo() {
    TEST("it follows the interfaces, and says when there is a new one to ask on");
    CastQuerier querier(freePort());
    EXPECT(!querier.open({}) && !querier.isOpen());
    EXPECT(!querier.open({parseIPv4Nbo("192.0.2.77")}) && !querier.isOpen()); // not this PC's
    EXPECT(querier.open({thisPc()}));
    EXPECT(!querier.moveTo({thisPc()}));
    EXPECT(!querier.moveTo({}));
    EXPECT(querier.isOpen()); // and waits for an interface to come
    EXPECT(querier.moveTo({thisPc()}));
    querier.close();
    EXPECT(!querier.isOpen() && !querier.hear());
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_querier", [] {
        EXPECT(netInit());
        theSearchAsksOnTheRightInterfaces();
        whatTheGroupHearsIsHeard();
        whatItAsksReachesTheGroup();
        aQuestionThatGoesNowhereIsTold();
        aPacketThatIsTooLongIsNotRead();
        interfacesComeAndGo();
    });
}
