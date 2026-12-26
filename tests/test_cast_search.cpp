// SPDX-License-Identifier: LGPL-3.0-or-later
// When this PC looks for Cast devices, against one inside this process. Packets and waiting
// are real, on a port of the test's own; the time the search is told is the test's.
#include "fake_cast_device.h"

#include "core/ipv4_util.h"
#include "net/cast_search.h"
#include "net/net_compat.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;
using namespace std::chrono_literals;
using satellite::parseIPv4Nbo;
using satellite::net::SocketWait;
using satellite::net::SocketWatch;

namespace {

// Longer than a search lasts by itself, and shorter than a device's records hold.
constexpr TimeMs A_WHILE = 30 * SECOND;
constexpr TimeMs AT_ONCE = 120; // the most RFC 6762 has a first question wait

// A search and the thread that drives it, with a clock the test can put forward.
class Driven {
  public:
    explicit Driven(uint16_t port)
        : search({[this] {
                      looks++;
                      return where;
                  },
                  true, port},
                 7) {}

    std::vector<uint32_t> where = {parseIPv4Nbo("127.0.0.1")};
    int looks = 0; // at the interfaces
    bool busy = false;
    TimeMs now = 1'000'000;
    CastSearcher search;

    void ask() {
        search.askedFor(now);
        search.goOn(now, busy);
    }
    void later(TimeMs by) {
        now += by;
        search.goOn(now, busy);
    }
    // Real time passes, and the search's with it, until `done`; the watch over every test
    // ends one that never is.
    template <typename Done> void until(const Done& done) {
        while (!done()) {
            const auto from = SocketWait::Clock::now();
            std::vector<SocketWatch> watched;
            if (const auto watch = search.watch()) watched.push_back(*watch);
            waits_.wait(watched, from + 5ms);
            const auto passed = std::chrono::duration_cast<std::chrono::milliseconds>(
                SocketWait::Clock::now() - from);
            later(passed.count());
        }
    }
    void untilFound() {
        until([this] {
            ask();
            return !search.devices().empty();
        });
    }
    void untilHeard(const FakeTv& tv, int questions) {
        until([&] { return tv.questions() >= questions; });
    }

  private:
    SocketWait waits_;
};

void nobodyAsks() {
    TEST("while nobody asks there is no socket, no question and nothing to wake for");
    Driven one(quietPort());
    one.later(A_WHILE);
    EXPECT(!one.search.isLooking() && !one.search.watch());
    EXPECT_EQ(one.search.wakeAt(), NEVER);
    EXPECT_EQ(one.looks, 0);
}

void somebodyAsks(const Keys& keys) {
    TEST("once somebody asks, a device on the network is found");
    const uint16_t port = quietPort();
    const FakeTv tv(keys, port);
    Driven one(port);
    one.untilFound();
    EXPECT(one.search.isLooking() && one.search.watch() && !one.search.isBlocked());
    const std::vector<AnnouncedDevice> found = one.search.devices();
    EXPECT(found.size() == 1 && found[0].name == "Test TV" && found[0].port == tv.port());

    TEST("each time it is asked it goes on for a few seconds, and it wakes to end");
    one.later(4 * SECOND);
    one.ask();
    one.later(4 * SECOND);
    EXPECT(one.search.isLooking());
    EXPECT(one.search.wakeAt() <= one.now + (4 * SECOND));
    one.later(4 * SECOND);
    EXPECT(!one.search.isLooking() && !one.search.watch());

    TEST("then nothing is asked any more, and what was found is known until its records end");
    EXPECT_EQ(one.search.devices().size(), size_t{1});
    const TimeMs next = one.search.wakeAt();
    EXPECT(next > one.now && next < one.now + (120 * SECOND));
    while (one.search.wakeAt() != NEVER) {
        one.later(one.search.wakeAt() - one.now);
        EXPECT(!one.search.isLooking()); // and with no socket nobody can be asked
    }
    EXPECT(one.search.devices().empty());

    TEST("and somebody who asks again finds it again");
    one.untilFound();
}

void aPictureIsUp(const Keys& keys) {
    TEST("while a picture is up the search goes on, whoever asks");
    const uint16_t port = quietPort();
    const FakeTv tv(keys, port);
    Driven one(port);
    one.busy = true;
    one.until([&] { return !one.search.devices().empty(); });
    one.later(A_WHILE);
    EXPECT(one.search.isLooking());

    TEST("and asks at once when somebody opens the list, however far off the next question is");
    while (one.search.wakeAt() < one.now + (10 * SECOND)) {
        one.later(one.search.wakeAt() - one.now);
    }
    const int asked = tv.questions();
    one.ask();
    EXPECT(one.search.wakeAt() <= one.now + AT_ONCE);
    one.untilHeard(tv, asked + 1);

    TEST("it is over with the picture");
    one.busy = false;
    one.later(A_WHILE);
    EXPECT(!one.search.isLooking());
}

void theNetworkChanges(const Keys& keys) {
    TEST("the interfaces are looked at when a search begins, and at most every five seconds");
    const uint16_t port = quietPort();
    Driven one(port);
    one.ask();
    EXPECT_EQ(one.looks, 1);
    for (int i = 0; i < 4; i++) {
        one.later(SECOND);
        one.ask();
    }
    EXPECT_EQ(one.looks, 1);
    one.later(SECOND);
    one.ask();
    EXPECT_EQ(one.looks, 2);

    TEST("with none left a question goes nowhere, which is told, and every read asks again");
    one.where.clear();
    one.later(5 * SECOND);
    one.ask();
    EXPECT(!one.search.isBlocked()); // none was due yet
    one.busy = true;
    while (!one.search.isBlocked()) one.later(one.search.wakeAt() - one.now);
    one.busy = false;
    EXPECT(one.search.isLooking());
    for (int reads = 0; reads < 3; reads++) {
        one.ask();
        EXPECT(one.search.wakeAt() <= one.now + AT_ONCE);
        one.later(2 * SECOND);
        EXPECT(one.search.isBlocked());
    }

    TEST("one that is new is asked on at once");
    const FakeTv late(keys, port);
    one.where = {parseIPv4Nbo("127.0.0.1")};
    one.later(5 * SECOND);
    EXPECT(one.search.wakeAt() > one.now + AT_ONCE);
    one.ask();
    EXPECT(one.search.wakeAt() <= one.now + AT_ONCE);
    one.untilHeard(late, 1);
    EXPECT(!one.search.isBlocked());
}

void theSystemRefuses(const Keys& keys) {
    TEST("a network that does not let this PC ask is told, and tried again after five seconds");
    const uint16_t port = quietPort();
    const FakeTv tv(keys, port);
    Driven one(port);
    one.where = {parseIPv4Nbo("192.0.2.1")}; // no address of this PC
    one.ask();
    EXPECT(one.search.isBlocked() && !one.search.isLooking() && !one.search.watch());
    one.later(SECOND);
    one.ask();
    EXPECT_EQ(one.looks, 1);
    EXPECT_EQ(one.search.wakeAt(), one.now + (4 * SECOND));
    one.where = {parseIPv4Nbo("127.0.0.1")};
    one.later(4 * SECOND);
    EXPECT_EQ(one.looks, 2);
    EXPECT(!one.search.isBlocked());
    one.untilFound();

    TEST("one nobody waits for any more is not tried again");
    Driven other(port);
    other.where.clear();
    other.ask();
    EXPECT(other.search.isBlocked());
    other.later(A_WHILE);
    EXPECT_EQ(other.looks, 1);
    EXPECT_EQ(other.search.wakeAt(), NEVER);
}

void theSocketFails(const Keys& keys) {
    TEST("a socket that only fails is given up, and five seconds later there is a new one");
    const uint16_t port = quietPort();
    const FakeTv tv(keys, port);
    Driven one(port);
    one.untilFound();
    one.busy = true;
    const auto watched = one.search.watch();
    EXPECT(watched.has_value());
    if (watched) closesocket(watched->socket); // under its feet
    for (int turns = 0; turns < 100 && one.search.isLooking(); turns++) one.later(0);
    EXPECT(!one.search.isLooking() && !one.search.watch());
    EXPECT_EQ(one.search.devices().size(), size_t{1});
    one.later((5 * SECOND) - 1);
    EXPECT(!one.search.isLooking());
    one.later(1);
    EXPECT(one.search.isLooking());
    const int asked = tv.questions();
    one.untilHeard(tv, asked + 1);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_search", [] {
        must(netInit());
        const Keys keys;
        nobodyAsks();
        somebodyAsks(keys);
        aPictureIsUp(keys);
        theNetworkChanges(keys);
        theSystemRefuses(keys);
        theSocketFails(keys);
    });
}
