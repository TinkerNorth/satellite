// SPDX-License-Identifier: LGPL-3.0-or-later
// The Cast port as the screen service uses it, on its own thread, against devices inside this
// process: they are found, a picture is started on one and ends, whoever ends it. Everything
// is real but the network, which is this PC alone, and the date.
#include "cast_loopback.h"
#include "net/net_compat.h"
#include "test_util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace satellite::cast;
using namespace satellite::cast::test;
using namespace std::chrono_literals;
using satellite::parseIPv4Nbo;
using satellite::screen::CastDevice;
using satellite::screen::CastEnding;
using satellite::screen::CastPicture;
using satellite::screen::CastRef;
using satellite::screen::CastSearch;
using satellite::screen::EndReason;

namespace {

using Words = std::vector<std::string>;

bool has(const Words& words, const std::string& word) {
    return std::find(words.begin(), words.end(), word) != words.end();
}

// The watch over every test ends a wait that is never over.
void until(const std::function<bool()>& done) {
    while (!done()) std::this_thread::sleep_for(2ms);
}

// The port with a network of its own, and what it tells.
class Pc {
  public:
    explicit Pc(const Keys& keys)
        : port(quietPort()), control(loopbackSetup(Proof(keys).anchors(), port, media)) {
        control.setFailedCallback([this](const CastEnding& ending) {
            const std::lock_guard lock(mutex_);
            endings_.push_back(ending);
        });
        control.setChangeCallback([this] { changes++; });
    }

  private:
    std::mutex mutex_;
    std::vector<CastEnding> endings_;

  public:
    const uint16_t port;
    std::shared_ptr<RecordedMedia> media = std::make_shared<RecordedMedia>();
    std::atomic<int> changes{0};
    CastControl control; // the last: until it is gone it may call

    CastDevice find(const std::string& name) {
        CastDevice out;
        until([&] {
            const std::vector<CastDevice> found = control.search().found;
            const auto device =
                std::find_if(found.begin(), found.end(),
                             [&](const CastDevice& one) { return one.name == name; });
            if (device != found.end()) out = *device;
            return device != found.end();
        });
        return out;
    }
    std::vector<CastEnding> endings() {
        const std::lock_guard lock(mutex_);
        return endings_;
    }
    CastEnding firstEnding() {
        until([this] { return !endings().empty(); });
        return endings().front();
    }
    void untilGiven(const std::string& what) {
        until([&] { return has(media->given(), what); });
    }
    CastStanding standingOf(CastRef device) const {
        const std::optional<CastPicture> picture = control.picture(device);
        return picture ? picture->standing : CastStanding::Off;
    }
};

std::string of(const CastDevice& device, const std::string& what) {
    return std::to_string(device.ref) + ": " + what;
}

void devicesAreFound(const Keys& keys) {
    TEST("nothing runs and nothing is known before the first call");
    Pc pc(keys);
    EXPECT(pc.control.supported());
    EXPECT(pc.control.found() == CastSearch{});

    TEST("a device is found while somebody asks, by its name and by a target of this PC's");
    const FakeTv tv(keys, pc.port);
    EXPECT(pc.control.search().searching);
    const CastDevice device = pc.find("Test TV");
    EXPECT(device.ref != 0 && device.model == "Chromecast");
    EXPECT(device.target == castTarget("00112233445566778899aabbccddeeff", Habits{}.id));
    EXPECT(device.addresses == std::vector<uint32_t>{parseIPv4Nbo("127.0.0.1")});
    EXPECT(pc.changes > 0);
    const CastSearch found = pc.control.found();
    EXPECT(found.searching && !found.blocked && found.found.size() == 1);
}

void aPictureStartsAndStops(const Keys& keys) {
    TEST("a picture is started: the receiver's offer reaches the media side");
    Pc pc(keys);
    const FakeTv tv(keys, pc.port);
    const CastDevice device = pc.find("Test TV");
    pc.control.start(device.ref, 1, true);
    pc.untilGiven(of(device, "candidate of s-1"));
    EXPECT(pc.media->given() ==
           Words({of(device, "offer s-1 with sound"), of(device, "candidate of s-1")}));
    EXPECT(pc.standingOf(device.ref) == CastStanding::Starting);

    TEST("the media side answers from a thread of its own, and the picture shows");
    std::thread([&] {
        ICastAnswers* const listener = pc.media->listener();
        EXPECT(listener != nullptr);
        if (listener == nullptr) return;
        listener->answer(device.ref, "s-1", "v=0 from the PC");
        listener->addCandidate(device.ref, "s-1", {"candidate:2", "0", 0});
    }).join();
    until([&] { return pc.standingOf(device.ref) == CastStanding::Showing; });
    const auto shown = pc.control.picture(device.ref);
    EXPECT(shown && shown->display == ReceiverStatus::Size({1920, 1080}));

    TEST("its sound is turned off and on, and live STREAM_OVERLAY toggles reach the TV");
    pc.control.setSound(device.ref, false);
    pc.untilGiven(of(device, "sound off"));
    pc.control.setOverlay(device.ref, StreamOverlayMode::Pinned);
    until([&] { return tv.lastOverlayMode() == "pinned"; });
    pc.control.setOverlay(device.ref, StreamOverlayMode::Off);
    until([&] { return tv.lastOverlayMode() == "off"; });

    TEST("it is stopped: the receiver closes with clean reason, and nobody is told what they asked "
         "for");
    pc.control.stop(device.ref, EndReason::AppExited);
    until([&] { return has(tv.told(), "dish:STOP"); });
    EXPECT_EQ(tv.lastStopReason(), std::string("appExited"));
    EXPECT(!tv.sawFailedStop());
    until([&] { return !pc.control.picture(device.ref); });
    EXPECT(pc.media->given().back() == of(device, "dropped"));
    EXPECT(pc.endings().empty());
}

void theTvEndsIt(const Keys& keys) {
    TEST("somebody leaves the receiver at the TV: its sender hears so, with the picture's number");
    Pc pc(keys);
    FakeTv tv(keys, pc.port);
    const CastDevice device = pc.find("Test TV");
    pc.control.start(device.ref, 7, true);
    pc.untilGiven(of(device, "candidate of s-1"));
    tv.closeReceiver();
    const CastEnding left = pc.firstEnding();
    EXPECT(left.device == device.ref && left.play == 7);
    EXPECT(left.reason == EndReason::Stopped && left.trouble == CastTrouble::LeftAtTv);
    until([&] { return !pc.control.picture(device.ref); });

    TEST("the stop that follows from that does nothing, and a new picture is not touched by it");
    pc.control.stop(device.ref, EndReason::Stopped);
    pc.control.start(device.ref, 8, false);
    until([&] { return tv.links() == 2; });
    pc.untilGiven(of(device, "offer s-1"));

    TEST("the link is cut: lost");
    tv.cutLink();
    until([&] { return pc.endings().size() == 2; });
    EXPECT(pc.endings()[1].play == 8 && pc.endings()[1].reason == EndReason::ViewerLost);
}

void aDeviceThatFailsTheProof(const Keys& keys) {
    TEST("a device that does not prove itself is told nothing, and the reason names no device");
    Pc pc(keys);
    Habits habits;
    habits.changeProof = [](Proof& proof) { proof.nonceSaid = Bytes(16, 7); };
    const FakeTv tv(keys, pc.port, habits);
    const CastDevice device = pc.find("Test TV");
    pc.control.start(device.ref, 1, true);
    const CastEnding ending = pc.firstEnding();
    EXPECT(ending.reason == EndReason::ViewerFailed && ending.trouble == CastTrouble::NotProven);
    EXPECT_EQ(ending.why, std::string(authFaultText(AuthFault::Nonce)));
    EXPECT(tv.told() == Words({"auth"}));
    EXPECT(pc.media->given().empty());
}

void aDeviceNobodyKnows(const Keys& keys) {
    TEST("a picture for a device that is not known is lost at once");
    Pc pc(keys);
    pc.control.start(99, 3, true);
    const CastEnding ending = pc.firstEnding();
    EXPECT(ending.device == 99 && ending.play == 3);
    EXPECT(ending.reason == EndReason::ViewerLost && ending.trouble == CastTrouble::Unreachable);
    EXPECT(!ending.why.empty());
}

void twoDevicesAtOnce(const Keys& keys) {
    TEST("a picture moves from one TV to another: the first is left while the second starts");
    Pc pc(keys);
    Habits second;
    second.name = "Bedroom TV";
    second.id = "8899aabbccddeeff";
    const FakeTv living(keys, pc.port);
    const FakeTv bedroom(keys, pc.port, second);
    const CastDevice one = pc.find("Test TV");
    const CastDevice other = pc.find("Bedroom TV");
    EXPECT(one.ref != other.ref && one.target != other.target);
    pc.control.start(one.ref, 1, true);
    pc.untilGiven(of(one, "candidate of s-1"));
    pc.control.stop(one.ref, EndReason::TakenOver);
    pc.control.start(other.ref, 2, true);
    pc.untilGiven(of(other, "candidate of s-1"));
    until([&] { return has(living.told(), "dish:STOP"); });
    until([&] { return !pc.control.picture(one.ref); });
    EXPECT(pc.standingOf(other.ref) == CastStanding::Starting);
    EXPECT(!has(bedroom.told(), "dish:STOP") && pc.endings().empty());
}

void itCloses(const Keys& keys) {
    TEST("closing ends what is up on purpose, and nobody is called after it");
    Pc pc(keys);
    FakeTv tv(keys, pc.port);
    const CastDevice device = pc.find("Test TV");
    pc.control.start(device.ref, 1, true);
    pc.untilGiven(of(device, "candidate of s-1"));
    pc.control.close();
    EXPECT(has(tv.told(), "dish:STOP"));
    EXPECT(pc.media->given().back() == of(device, "dropped"));
    EXPECT(!pc.control.picture(device.ref) && !pc.control.found().searching);
    const int changes = pc.changes;
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(pc.changes.load(), changes);
    EXPECT(pc.endings().empty());

    TEST("it can be used again, and a device has the number it had");
    EXPECT(pc.find("Test TV").ref == device.ref);

    TEST("a TV that says nothing any more does not hold it up");
    pc.control.start(device.ref, 2, true);
    pc.untilGiven(of(device, "candidate of s-1"));
    until([&] { return pc.media->given().size() == 5; });
    tv.goSilent();
    pc.control.close(); // the watch over every test ends one that never returns
    EXPECT(!pc.control.picture(device.ref) && pc.endings().empty());

    TEST("who sends the picture has somebody to answer for as long as this is there, no longer");
    std::shared_ptr<RecordedMedia> media;
    {
        const Pc other(keys);
        media = other.media;
        EXPECT(media->listener() == &other.control);
    }
    EXPECT(media->listener() == nullptr);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_control", [] {
        must(netInit());
        const Keys keys;
        devicesAreFound(keys);
        aPictureStartsAndStops(keys);
        theTvEndsIt(keys);
        aDeviceThatFailsTheProof(keys);
        aDeviceNobodyKnows(keys);
        twoDevicesAtOnce(keys);
        itCloses(keys);
    });
}
