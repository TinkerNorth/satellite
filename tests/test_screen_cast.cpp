// SPDX-License-Identifier: LGPL-3.0-or-later
// The screen's owner and Cast devices: what each device may choose from, what becomes of a
// picture on a TV and who hears why it ended. First with a port a test can answer for, then
// with the real one and a device inside this process.
#include "cast_loopback.h"
#include "screen_host_fixture.h"

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;
using satellite::parseIPv4Nbo;
using satellite::cast::CastStanding;
using satellite::cast::CastTrouble;

namespace {

constexpr CastRef LIVING_ROOM = 4;
constexpr CastRef BEDROOM = 5;

uint32_t address(const char* text) { return parseIPv4Nbo(text); }

CastDevice livingRoom(const char* at = "192.0.2.20") {
    return {LIVING_ROOM, "cast:4", "Living room TV", "Google TV", {address(at)}};
}
CastDevice bedroom() {
    return {BEDROOM, "cast:5", "Bedroom TV", "Chromecast", {address("192.0.2.21")}};
}

// What a device at this address may choose from.
std::string targetsFor(ScreenHostFixture& host, const char* asker = "192.0.2.30") {
    std::string out;
    for (const CastDevice& device : host.screen.castTargets(address(asker)).found) {
        out += device.target + " ";
    }
    return out;
}
void untilTargets(ScreenHostFixture& host, const std::string& targets,
                  const char* asker = "192.0.2.30") {
    EXPECT_TELLING(waitUntil([&] { return targetsFor(host, asker) == targets; }),
                   targetsFor(host, asker));
}

ScreenRequest to(const ScreenDevice& device, const std::string& target,
                 SoundTarget sound = SoundTarget::Picture) {
    return device.elsewhere(PictureTarget::Cast, sound, target);
}

bool onTv(ScreenHostFixture& host) { return host.screen.view("b").view.video == Where::Cast; }

void testTheList() {
    TEST("a TV does not see itself in the list, and every other device sees it");
    ScreenHostFixture host;
    host.cast.set({livingRoom(), bedroom()});
    host.screen.start();
    untilTargets(host, "cast:4 cast:5 ");
    EXPECT_EQ(targetsFor(host, "192.0.2.20"), std::string("cast:5 "));
    EXPECT_EQ(targetsFor(host, "192.0.2.21"), std::string("cast:4 "));
    EXPECT_EQ(targetsFor(host, "no address"), std::string("cast:4 cast:5 "));

    TEST("its address is another one since it was found");
    host.cast.set({livingRoom("192.0.2.99"), bedroom()});
    untilTargets(host, "cast:5 ", "192.0.2.99");
    EXPECT_EQ(targetsFor(host, "192.0.2.20"), std::string("cast:4 cast:5 "));

    TEST("a program on this PC is no TV, and sees the one that runs here as well");
    host.cast.set({livingRoom("127.0.0.1"), bedroom()});
    untilTargets(host, "cast:4 cast:5 ", "192.0.2.99");
    EXPECT_EQ(targetsFor(host, "127.0.0.1"), std::string("cast:4 cast:5 "));
    host.cast.set({livingRoom("192.0.2.99"), bedroom()});
    untilTargets(host, "cast:5 ", "192.0.2.99");

    TEST("one that names itself is served like any other");
    ScreenDevice itself(host, "a");
    itself.caller.ipv4 = address("192.0.2.99");
    EXPECT(itself.ask(to(itself, "cast:4")) == ScreenAnswer::Ok);
    EXPECT(onTv(host));

    TEST("one that is not seen any more cannot be named");
    host.cast.set({livingRoom()});
    untilTargets(host, "cast:4 ");
    EXPECT(itself.ask(to(itself, "cast:5")) == ScreenAnswer::UnknownTarget);

    TEST("but the one that shows the picture can, and keeps its name");
    host.cast.set({});
    untilTargets(host, "");
    EXPECT(itself.ask(to(itself, "cast:4", SoundTarget::None)) == ScreenAnswer::Ok);
    const ScreenDocument shown = itself.read();
    EXPECT(shown.cast && shown.cast->name == "Living room TV");
    EXPECT(onTv(host));
}

void testTheSearch() {
    TEST("nobody asks: nothing is searched for, whatever the port finds");
    ScreenHostFixture host;
    host.cast.set({livingRoom()});
    host.screen.start();
    const ScreenDevice phone(host, "a");
    EXPECT(phone.host.screen.put(phone.caller, to(phone, "cast:4")) == ScreenAnswer::UnknownTarget);
    EXPECT_EQ(host.cast.searches.load(), 0);

    TEST("each read asks the port once more, and says that a search runs");
    EXPECT(host.screen.castTargets(address("192.0.2.30")).searching);
    EXPECT(waitUntil([&] { return host.cast.searches >= 1; }));
    const int searches = host.cast.searches;
    untilTargets(host, "cast:4 ");
    EXPECT(waitUntil([&] { return host.cast.searches > searches; }));

    TEST("a PC that cannot ask the network: no search runs, and the log says so once");
    const std::string said = "Satellite cannot ask the network for Cast devices";
    host.cast.blocked = true;
    host.cast.set({});
    EXPECT(waitUntil([&] { return !host.screen.castTargets(0).searching; }));
    EXPECT(waitUntil([&] { return host.log.count(said) == 1; }));
    host.cast.set({});
    untilTargets(host, "");
    EXPECT_EQ(host.log.count(said), 1);
    host.cast.blocked = false;
    host.cast.set({livingRoom()});
    untilTargets(host, "cast:4 ");
    EXPECT(host.screen.castTargets(0).searching);
    EXPECT_EQ(host.log.count(said), 1);
}

void testNothingToSend() {
    TEST("a PC with no screen to show looks for no TV, whether it has a sound or not");
    NoSound silent;
    SyntheticSound heard;
    for (ISoundPort* const sound : std::initializer_list<ISoundPort*>{&silent, &heard}) {
        NoPicture picture;
        DesktopOnly apps;
        ListedCast cast;
        cast.set({livingRoom()});
        NoKeepAwake keepAwake;
        UdpMediaSocket socket;
        QuietGamepad gamepad;
        QuietClient client;
        KeptLog log;
        ScreenEpoch epoch{1};
        SessionService sessions(gamepad, client, log);
        ScreenService screen({picture, *sound, apps, cast, keepAwake, socket},
                             {[] { return true; }, [] { return uint16_t{0}; }}, sessions, epoch,
                             log, fastestGfKernel().multiplyAdd);
        screen.start();
        const CastSearch search = screen.castTargets(0);
        EXPECT(!search.searching && search.found.empty());
        std::this_thread::sleep_for(50ms); // a worker that would search has had its time
        EXPECT_EQ(cast.searches.load(), 0);
        screen.stop();
    }
}

void testWhoSentIt() {
    TEST("the device that sent the picture to the TV reads so, and another reads it did not");
    ScreenHostFixture host;
    host.cast.set({livingRoom()});
    host.screen.start();
    ScreenDevice phone(host, "a");
    ScreenDevice tablet(host, "b");
    untilTargets(host, "cast:4 ");
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    EXPECT(phone.read().view.castIsOwn && !tablet.read().view.castIsOwn);

    TEST("the other sends it there once more: it stays the first one's, and so does its end");
    EXPECT(tablet.ask(to(tablet, "cast:4")) == ScreenAnswer::Ok);
    EXPECT(phone.read().view.castIsOwn && !tablet.read().view.castIsOwn);
    host.cast.fail(LIVING_ROOM, EndReason::ViewerLost);
    EXPECT(phone.endedWith() == EndReason::ViewerLost);
    EXPECT(tablet.endedWith() == EndReason::None);
}

void testTheRightPicture() {
    TEST("a late word about an earlier picture does not end the one that is there now");
    ScreenHostFixture host;
    host.cast.set({livingRoom()});
    host.screen.start();
    ScreenDevice phone(host, "a");
    untilTargets(host, "cast:4 ");
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return host.cast.playOn(LIVING_ROOM) != 0; }));
    const uint32_t first = host.cast.playOn(LIVING_ROOM);
    EXPECT(phone.ask(phone.elsewhere(PictureTarget::None, SoundTarget::None)) == ScreenAnswer::Ok);
    host.cast.failPlay(LIVING_ROOM, first, EndReason::ViewerLost); // when nothing is there
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    host.cast.failPlay(LIVING_ROOM, first, EndReason::ViewerLost);
    EXPECT(onTv(host) && phone.endedWith() == EndReason::None);
    EXPECT(!host.screen.overview().castFailure);
    EXPECT(waitUntil([&] {
        const uint32_t now = host.cast.playOn(LIVING_ROOM);
        return now != 0 && now != first;
    }));
    host.cast.fail(LIVING_ROOM, EndReason::ViewerLost);
    EXPECT(!onTv(host) && phone.endedWith() == EndReason::ViewerLost);

    TEST("the program ends: the TV is told why, and the port is closed once it was");
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    host.screen.stop();
    EXPECT(host.cast.calls().ends_with("start 4 with sound;stop 4 shutdown;close;"));
}

void testWhatTheOperatorReads() {
    TEST("the operator reads which TV shows the picture, and how it goes there");
    ScreenHostFixture host;
    host.cast.set({livingRoom()});
    host.screen.start();
    ScreenDevice phone(host, "a");
    untilTargets(host, "cast:4 ");
    EXPECT(!host.screen.overview().cast && !host.screen.overview().castPicture);
    CastPicture picture;
    picture.standing = CastStanding::Showing;
    picture.display = {1920, 1080};
    picture.figures.framesPerSecond = 59.9;
    host.cast.show(picture);
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return host.screen.overview().castPicture == picture; }));
    const ScreenOverview shown = host.screen.overview();
    EXPECT(shown.cast && shown.cast->name == "Living room TV");

    TEST("one the port has said nothing of yet is starting");
    host.cast.show({});
    EXPECT(waitUntil([&] { return host.screen.overview().castPicture == CastPicture{}; }));

    TEST("a TV that did not prove what it is: the operator reads which, the log does not");
    host.cast.fail(LIVING_ROOM, EndReason::ViewerFailed, CastTrouble::NotProven);
    const ScreenOverview failed = host.screen.overview();
    EXPECT(!failed.cast && !failed.castPicture);
    EXPECT(failed.castFailure && failed.castFailure->name == "Living room TV");
    EXPECT(failed.castFailure && failed.castFailure->trouble == CastTrouble::NotProven);
    EXPECT(failed.castFailure && failed.castFailure->reason == EndReason::ViewerFailed);
    EXPECT(host.log.has("The Cast device did not prove that it is one: it is a test"));

    TEST("that is there until a picture goes to a TV again");
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    EXPECT(!host.screen.overview().castFailure);

    TEST("any other end by itself is said in the log with its reason, and names no TV either");
    host.cast.fail(LIVING_ROOM, EndReason::ViewerLost, CastTrouble::LinkLost);
    EXPECT(host.log.has("The picture on the Cast device ended: it is a test"));
    EXPECT(!host.log.has("Living room") && !host.log.has("cast:4"));

    TEST("an end somebody asked for is no failure");
    EXPECT(phone.ask(to(phone, "cast:4")) == ScreenAnswer::Ok);
    host.screen.stopShowing();
    EXPECT(!host.screen.overview().castFailure);

    TEST("and an old failure is not told any more");
    ScreenWaits waits;
    waits.castFailureStays = 0ms;
    ScreenHostFixture later({}, waits);
    later.cast.set({livingRoom()});
    later.screen.start();
    ScreenDevice tablet(later, "a");
    untilTargets(later, "cast:4 ");
    EXPECT(tablet.ask(to(tablet, "cast:4")) == ScreenAnswer::Ok);
    later.cast.fail(LIVING_ROOM, EndReason::ViewerLost);
    EXPECT(!later.screen.overview().castFailure);
}

// ---- The real port, and a device inside this process ---------------------------------

namespace on_tv = satellite::cast::test;

// Everything there is but the TV, on a network that is this PC alone.
struct WholePc {
    explicit WholePc(const on_tv::Keys& keys)
        : cast(on_tv::loopbackSetup(on_tv::Proof(keys).anchors(), mdnsPort, media)) {
        host.screen.start();
    }

    const uint16_t mdnsPort = on_tv::quietPort();
    std::shared_ptr<on_tv::RecordedMedia> media = std::make_shared<on_tv::RecordedMedia>();
    satellite::cast::CastControl cast;
    ScreenHostFixture host{{}, {}, &cast};

    std::string target() {
        std::string out;
        EXPECT(waitUntil([&] {
            const std::vector<CastDevice> found =
                host.screen.castTargets(address("192.0.2.30")).found;
            if (!found.empty()) out = found[0].target;
            return !found.empty();
        }));
        return out;
    }
    // A phone sends the picture to the only TV, and its receiver has offered a stream.
    void untilOffered(ScreenDevice& phone) {
        const size_t before = media->given().size();
        EXPECT(phone.ask(to(phone, target())) == ScreenAnswer::Ok);
        EXPECT(waitUntil([&] { return media->given().size() >= before + 2; }));
    }
    CastStanding standing() {
        const std::optional<CastPicture> picture = host.screen.overview().castPicture;
        return picture ? picture->standing : CastStanding::Off;
    }
};

bool wasTold(const on_tv::FakeTv& tv, const std::string& what) {
    const std::vector<std::string> told = tv.told();
    return std::find(told.begin(), told.end(), what) != told.end();
}

void testAPictureOnATv(const on_tv::Keys& keys) {
    TEST("a phone sends the picture to a TV: every device reads where it is, and the receiver "
         "is started");
    WholePc pc(keys);
    const on_tv::FakeTv tv(keys, pc.mdnsPort);
    ScreenDevice phone(pc.host, "a");
    pc.untilOffered(phone);
    const ScreenDocument read = pc.host.screen.view("b");
    EXPECT(read.view.video == Where::Cast && read.view.audio == Where::Cast);
    EXPECT(read.cast && read.cast->name == "Test TV" && read.cast->target == pc.target());
    EXPECT(waitUntil([&] { return pc.standing() == CastStanding::Starting; }));
    EXPECT(waitUntil([&] { return pc.host.keepAwake.awake.load(); }));

    TEST("the picture shows there once the media side has answered, starting with overlay off");
    pc.media->listener()->answer(read.view.cast, "s-1", "v=0 from the PC");
    EXPECT(waitUntil([&] { return pc.standing() == CastStanding::Showing; }));
    EXPECT_EQ(tv.lastStartOverlay(), std::string("off"));
    EXPECT_EQ(tv.lastStartCaptureStrategy(), std::string("mirror"));

    TEST("toggling Telemetry HUD live reaches Chromecast with STREAM_OVERLAY");
    EXPECT(pc.host.screen.setCastOverlay(satellite::cast::StreamOverlayMode::Pinned));
    EXPECT(waitUntil([&] { return tv.lastOverlayMode() == "pinned"; }));
    EXPECT(pc.host.screen.setCastOverlay(satellite::cast::StreamOverlayMode::Off));
    EXPECT(waitUntil([&] { return tv.lastOverlayMode() == "off"; }));

    TEST("the program ends: the receiver is closed cleanly before it has");
    pc.host.screen.stop();
    EXPECT(wasTold(tv, "dish:STOP"));
    EXPECT_EQ(tv.lastStopReason(), std::string("stopped"));
    EXPECT(!tv.sawFailedStop());
}

struct OtherEnding {
    const char* what;
    std::function<void(WholePc&, ScreenDevice&)> act;
    EndReason read; // by the device that sent the picture
};

void testEveryOtherEnding(const on_tv::Keys& keys) {
    const std::vector<OtherEnding> rows = {
        {"the operator stops it", [](WholePc& pc, ScreenDevice&) { pc.host.screen.stopShowing(); },
         EndReason::AdminStopped},
        {"the switch is turned off", [](WholePc& pc, ScreenDevice&) { pc.host.allow(false); },
         EndReason::DisabledByHost},
        {"the app exits", [](WholePc& pc, ScreenDevice&) { pc.host.apps.set({}); },
         EndReason::AppExited},
        {"its sender stops it",
         [](WholePc&, ScreenDevice& phone) {
             EXPECT(phone.ask(phone.elsewhere(PictureTarget::None, SoundTarget::None)) ==
                    ScreenAnswer::Ok);
         },
         EndReason::None},
        {"another device takes it over",
         [](WholePc& pc, ScreenDevice&) {
             ScreenDevice tablet(pc.host, "b");
             EXPECT(tablet.play() == ScreenAnswer::Ok);
         },
         EndReason::TakenOver},
        {"the operator disconnects its sender",
         [](WholePc& pc, ScreenDevice&) {
             pc.host.sessions.closeSessionsForDevice("a", CLOSE_REASON_KICKED);
         },
         EndReason::Stopped},
    };
    for (const OtherEnding& row : rows) {
        TEST(std::string(row.what) + ": the receiver is told to stop, and the sender reads why");
        WholePc pc(keys);
        const on_tv::FakeTv tv(keys, pc.mdnsPort);
        pc.host.apps.set({{"playnite", "playnite", "Playnite", true}});
        ScreenDevice phone(pc.host, "a");
        EXPECT(waitUntil([&] { return phone.read().apps.size() == 2; }));
        ScreenRequest play = to(phone, pc.target());
        play.app = "playnite";
        EXPECT(phone.ask(play) == ScreenAnswer::Ok);
        EXPECT(waitUntil([&] { return pc.media->given().size() == 2; }));
        row.act(pc, phone);
        EXPECT(waitUntil([&] { return wasTold(tv, "dish:STOP"); }));
        EXPECT(!tv.sawFailedStop());
        if (row.read == EndReason::AppExited) {
            EXPECT_EQ(tv.lastStopReason(), std::string("appExited"));
        } else {
            EXPECT_EQ(tv.lastStopReason(), std::string("stopped"));
        }
        EXPECT(phone.endedWith() == row.read);
        EXPECT(!pc.host.screen.overview().castFailure);
    }

    TEST("somebody leaves the receiver at the TV: stopped, for everybody");
    WholePc pc(keys);
    on_tv::FakeTv tv(keys, pc.mdnsPort);
    ScreenDevice phone(pc.host, "a");
    pc.untilOffered(phone);
    tv.closeReceiver();
    EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::Stopped; }));
    EXPECT(!onTv(pc.host));
}

void testATvThatIsNone(const on_tv::Keys& keys) {
    TEST("a device that does not prove itself: nothing is started on it, its sender reads "
         "viewerFailed, and the operator reads which it was");
    WholePc pc(keys);
    on_tv::Habits habits;
    habits.changeProof = [](on_tv::Proof& proof) { proof.linkSigned = on_tv::bytesOf("another"); };
    const on_tv::FakeTv tv(keys, pc.mdnsPort, habits);
    ScreenDevice phone(pc.host, "a");
    EXPECT(phone.ask(to(phone, pc.target())) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::ViewerFailed; }));
    const auto failure = pc.host.screen.overview().castFailure;
    EXPECT(failure && failure->name == "Test TV" && failure->trouble == CastTrouble::NotProven);
    EXPECT(waitUntil([&] { return pc.host.log.has("did not prove that it is one: "); }));
    EXPECT(!pc.host.log.has("Test TV"));
    EXPECT(tv.told() == std::vector<std::string>{"auth"});
    EXPECT(pc.media->given().empty());
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_cast", [] {
        const on_tv::Keys keys;
        testAPictureOnATv(keys);
        testEveryOtherEnding(keys);
        testATvThatIsNone(keys);
        testTheList();
        testTheSearch();
        testNothingToSend();
        testWhoSentIt();
        testTheRightPicture();
        testWhatTheOperatorReads();
    });
}
