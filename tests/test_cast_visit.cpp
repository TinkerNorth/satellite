// SPDX-License-Identifier: LGPL-3.0-or-later
// This PC at one Cast device, against a device inside this process: the whole way from the
// first connection to the receiver's offer and to the end. Waiting is real, and the time the
// visit is told is the test's, so nothing sits a limit out.
#include "fake_cast_device.h"
#include "recorded_media.h"

#include "core/ipv4_util.h"
#include "net/cast_visit.h"
#include "net/net_compat.h"
#include "test_util.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;
using namespace std::chrono_literals;
using satellite::parseIPv4Nbo;
using satellite::net::SocketWait;
using satellite::net::SocketWatch;
using satellite::screen::CastRef;
using satellite::screen::EndReason;

namespace {

constexpr CastRef LIVING_ROOM = 4;

uint32_t thisPc() { return parseIPv4Nbo("127.0.0.1"); }

using Words = std::vector<std::string>;

bool has(const Words& words, const std::string& word) {
    return std::find(words.begin(), words.end(), word) != words.end();
}

// A visit, the thread that drives it, and a clock the test can put forward.
class Driven {
  public:
    explicit Driven(const FakeTv& tv) : Driven(tv.anchors(), tv.port()) {}
    Driven(CastAnchors anchors, uint16_t port)
        : anchors_(std::move(anchors)),
          visit(LIVING_ROOM, {"0011", "Test TV", "Chromecast", {thisPc()}, port},
                {anchors_, media, wallClock_}, "sender-7") {}

  private:
    CastAnchors anchors_;
    std::function<int64_t()> wallClock_ = [] { return NOW; };
    SocketWait waits_;

  public:
    RecordedMedia media;
    CastVisit visit;
    TimeMs now = 1'000'000;
    std::vector<ReportEnd> ends;

    void tell(const CastEvent& event) {
        visit.tell(event, now);
        goOn();
    }
    void later(TimeMs by) {
        now += by;
        goOn();
    }
    // Real time passes, and the visit's with it; the watch over every test ends one that
    // waits for what never comes.
    template <typename Done> void until(const Done& done) {
        while (!done()) {
            const auto from = SocketWait::Clock::now();
            std::vector<SocketWatch> watched;
            if (const auto watch = visit.watch()) watched.push_back(*watch);
            waits_.wait(watched, from + 5ms);
            const auto passed = std::chrono::duration_cast<std::chrono::milliseconds>(
                SocketWait::Clock::now() - from);
            later(passed.count());
        }
    }
    // Time passes for a device that answers: what it says is real, and has to arrive.
    void sixSecondsPass() {
        later(6 * SECOND);
        // A device that was heard just now is not asked for five seconds.
        until([this] { return visit.isOver() || visit.wakeAt() - now > 4500; });
    }
    void untilOffered() {
        until([this] { return has(media.given(), "4: candidate of s-1"); });
    }
    void untilOver() {
        until([this] { return visit.isOver(); });
    }
    void untilEnded() {
        until([this] { return !ends.empty(); });
    }
    // How the picture ended, and that it ended once.
    bool ended(EndReason reason, CastTrouble trouble) const {
        const bool right =
            ends.size() == 1 && ends[0].reason == reason && ends[0].trouble == trouble;
        EXPECT_TELLING(right, ends.size()
                                  << " ends, the first: " << (ends.empty() ? "" : ends[0].why));
        return right;
    }

  private:
    void goOn() {
        visit.goOn(now);
        for (const ReportEnd& end : visit.takeEnds()) ends.push_back(end);
    }
};

void aPictureStartsAndStops(const Keys& keys) {
    TEST("the device proves itself, the receiver is started, and its offer reaches the media "
         "side");
    const FakeTv tv(keys, quietPort());
    Driven one(tv);
    EXPECT(one.visit.isOver());
    one.tell(PlayAsked{true});
    EXPECT(!one.visit.isOver());
    EXPECT(one.visit.session().standing() == CastStanding::Starting);
    one.untilOffered();
    EXPECT(tv.told() ==
           Words({"auth", "connection:CONNECT", "platform:GET_STATUS", "platform:LAUNCH",
                  "connection:CONNECT", "dish:PING", "dish:STREAM_START"}));
    EXPECT(one.media.given() == Words({"4: offer s-1 with sound", "4: candidate of s-1"}));
    const OfferedStream offered = one.media.offered();
    EXPECT_EQ(offered.offer.sdp, std::string("v=0 from the TV"));
    EXPECT(offered.display == ReceiverStatus::Size({1920, 1080}));
    EXPECT_EQ(offered.ownAddress, thisPc());

    TEST("the media side's answer goes back, and the picture shows");
    one.tell(StreamAnswered{"s-1", "v=0 from the PC"});
    one.tell(CandidateFound{"s-1", {"candidate:2", "0", 0}});
    one.until([&] { return one.visit.session().standing() == CastStanding::Showing; });
    one.until([&] { return tv.told().size() >= 9; });
    const Words told = tv.told();
    EXPECT(told[7] == "dish:STREAM_ANSWER" && told[8] == "dish:STREAM_ICE");

    TEST("its figures are read every few seconds");
    one.later(5 * SECOND);
    one.until([&] { return one.visit.session().figures().framesPerSecond.has_value(); });

    TEST("it is stopped: the stream is dropped, the receiver closes and the link with it");
    one.tell(StopAsked{});
    EXPECT(one.media.given().back() == "4: dropped");
    one.untilOver();
    EXPECT(has(tv.told(), "dish:STOP"));
    EXPECT(one.visit.wakeAt() == NEVER && !one.visit.watch());
    EXPECT(one.ends.empty() && tv.links() == 1);

    TEST("another picture on it starts from the beginning, on a new link");
    one.tell(PlayAsked{false});
    one.until([&] { return one.media.given().back() == "4: candidate of s-1"; });
    EXPECT(has(one.media.given(), "4: offer s-1"));
    EXPECT_EQ(tv.links(), 2);
}

struct FailedProof {
    const char* what;
    std::function<void(Proof&)> change;
    AuthFault fault;
};

void aDeviceThatDoesNotProveItself(const Keys& keys) {
    const std::vector<FailedProof> rows = {
        {"one that signed another connection's certificate",
         [](Proof& proof) { proof.linkSigned = Bytes(300, 7); }, AuthFault::Signature},
        {"one that answers another challenge", [](Proof& proof) { proof.nonceSaid = Bytes(16, 7); },
         AuthFault::Nonce},
        {"one that says of no challenge which it answers",
         [](Proof& proof) { proof.nonceSaid.reset(); }, AuthFault::Nonce},
        {"one whose certificate has run out",
         [](Proof& proof) { proof.device.dates.untilS = NOW - 1; }, AuthFault::OutOfDate},
        {"one with an authority of its own making",
         [&](Proof& proof) { proof.rootKey = keys.stranger.get(); }, AuthFault::UnknownRoot},
    };
    for (const FailedProof& row : rows) {
        TEST(std::string(row.what) + " is asked nothing more, and nothing is started on it");
        Habits habits;
        habits.changeProof = row.change;
        const FakeTv tv(keys, quietPort(), habits);
        Driven one(tv);
        one.tell(PlayAsked{true});
        one.untilOver();
        EXPECT(one.ended(EndReason::ViewerFailed, CastTrouble::NotProven));
        EXPECT_EQ(std::string(one.ends.empty() ? "" : one.ends[0].why),
                  std::string(authFaultText(row.fault)));
        EXPECT(tv.told() == Words({"auth"}));
        EXPECT(one.media.given().empty());
    }

    TEST("nor is a genuine one, by a PC that does not know its authority");
    const FakeTv stranger(keys, quietPort());
    Driven release(castAnchors(), stranger.port());
    release.tell(PlayAsked{true});
    release.untilOver();
    EXPECT(release.ended(EndReason::ViewerFailed, CastTrouble::NotProven));
    EXPECT(stranger.told() == Words({"auth"}));

    TEST("one that never answers the challenge is left after ten seconds");
    Habits mute;
    mute.answersChallenge = false;
    const FakeTv tv(keys, quietPort(), mute);
    Driven one(tv);
    const TimeMs from = one.now;
    one.tell(PlayAsked{true});
    one.until([&] { return tv.told() == Words({"auth"}); });
    one.later(from + (10 * SECOND) - 1 - one.now);
    EXPECT(one.ends.empty());
    one.later(1);
    EXPECT(one.ended(EndReason::ViewerFailed, CastTrouble::NotProven) && one.visit.isOver());
    EXPECT(tv.told() == Words({"auth"}));
}

void everyLinkIsChallengedAnew(const Keys& keys) {
    TEST("each connection is challenged with a nonce of its own");
    std::mutex mutex;
    std::vector<Bytes> nonces;
    Habits habits;
    habits.changeProof = [&](Proof& proof) { // on the device's thread
        const std::lock_guard lock(mutex);
        nonces.push_back(proof.nonceSigned);
    };
    const FakeTv tv(keys, quietPort(), habits);
    Driven one(tv);
    for (int i = 0; i < 2; i++) {
        one.tell(PlayAsked{true});
        one.until([&] { return !one.media.given().empty() && one.media.given().size() % 3 == 2; });
        one.tell(StopAsked{});
        one.untilOver();
    }
    const std::lock_guard lock(mutex);
    EXPECT(nonces.size() == 2 && nonces[0] != nonces[1]);
    EXPECT(nonces.size() == 2 && nonces[0] != Bytes(16, 0));
}

void theTvEndsIt(const Keys& keys) {
    TEST("somebody closes the receiver at the TV: stopped");
    FakeTv tv(keys, quietPort());
    Driven one(tv);
    one.tell(PlayAsked{true});
    one.untilOffered();
    tv.closeReceiver();
    one.untilOver();
    EXPECT(one.ended(EndReason::Stopped, CastTrouble::LeftAtTv));
    EXPECT(one.media.given().back() == "4: dropped");

    TEST("the receiver cannot play it: the picture ends, and the receiver stays to say so");
    one.ends.clear();
    one.tell(PlayAsked{true});
    one.until([&] { return one.media.given().back() == "4: candidate of s-1"; });
    tv.failStream("decoder-failed");
    one.untilEnded();
    EXPECT(one.ended(EndReason::ViewerFailed, CastTrouble::StreamFailed));
    EXPECT(!one.visit.isOver() && one.visit.session().standing() == CastStanding::Off);
    EXPECT(!has(tv.told(), "dish:STOP"));

    TEST("a picture asked for meanwhile takes the receiver that is open");
    const int links = tv.links();
    one.tell(PlayAsked{false});
    one.until([&] { return one.media.given().back() == "4: candidate of s-3"; });
    EXPECT_EQ(tv.links(), links);

    TEST("one nobody asks for: after thirty seconds the receiver is closed");
    tv.failStream("unsupported");
    one.until([&] { return one.ends.size() == 2; });
    for (int i = 0; i < 4; i++) one.sixSecondsPass();
    EXPECT(!one.visit.isOver() && !has(tv.told(), "dish:STOP"));
    one.later(6 * SECOND);
    one.untilOver();
    EXPECT(has(tv.told(), "dish:STOP"));
}

void theDeviceVanishes(const Keys& keys) {
    TEST("the link is cut: the picture is lost at once");
    FakeTv cut(keys, quietPort());
    Driven one(cut);
    one.tell(PlayAsked{true});
    one.untilOffered();
    cut.cutLink();
    one.untilOver();
    EXPECT(one.ended(EndReason::ViewerLost, CastTrouble::LinkLost));
    EXPECT(one.media.given().back() == "4: dropped");

    TEST("the device goes silent on a link that is up: it is lost after ten seconds");
    FakeTv silent(keys, quietPort());
    Driven other(silent);
    other.tell(PlayAsked{true});
    other.untilOffered();
    silent.goSilent();
    const TimeMs from = other.now;
    while (!other.visit.isOver() && other.now < from + (60 * SECOND)) other.later(SECOND);
    EXPECT(other.ended(EndReason::ViewerLost, CastTrouble::LinkLost));
    EXPECT_TELLING(other.now - from <= 10 * SECOND, other.now - from << " ms");

    TEST("nobody is where it was: it cannot be reached");
    Driven none(cut.anchors(), 1); // tcpmux, which nothing serves
    none.tell(PlayAsked{true});
    none.untilOver();
    EXPECT(none.ended(EndReason::ViewerLost, CastTrouble::Unreachable));

    TEST("a visit that connects again goes to where the device is by then");
    none.ends.clear();
    none.visit.isAt({"0011", "Test TV", "Chromecast", {thisPc()}, cut.port()});
    none.tell(PlayAsked{true});
    // The receiver still runs on it, and counts on from the stream it had.
    none.until([&] { return has(none.media.given(), "4: candidate of s-2"); });
    EXPECT(none.ends.empty());
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_visit", [] {
        must(netInit());
        const Keys keys;
        aPictureStartsAndStops(keys);
        aDeviceThatDoesNotProveItself(keys);
        everyLinkIsChallengedAnew(keys);
        theTvEndsIt(keys);
        theDeviceVanishes(keys);
    });
}
