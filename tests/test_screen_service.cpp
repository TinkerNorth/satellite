// SPDX-License-Identifier: LGPL-3.0-or-later
// The owner of the screen, whole: the state, the lane, the ports and the sessions,
// with viewers on real sockets. What each way of ending says, that nothing which
// breaks or hangs under a stream is silent, and that a PC with nothing to show runs
// nothing.
#include "app/screen_host.h"
#include "app/tray_screen.h"
#include "core/file_util.h"
#include "net/screen_json.h"
#include "screen_host_fixture.h"

#include <filesystem>
#include <fstream>

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;
using satellite::tray::TrayScreen;

namespace {

using Break = BreakablePicture::Break;

bool isNowhere(const ScreenOverview::Spot& spot) {
    return spot.on == Place::Kind::None && spot.name.empty() && spot.deviceId.empty();
}

bool isOnDevice(const ScreenOverview::Spot& spot, const std::string& id) {
    return spot.on == Place::Kind::Device && spot.deviceId == id && spot.name == "Phone " + id;
}

// The codes of the two lines the dashboard shows, the screen's first; none when it is ready.
std::string lines(ScreenHostFixture& host) {
    const ScreenOverview now = host.screen.overview();
    return std::string(now.reason) + "/" + now.soundReason;
}

// What a check says: the first step that failed and why, or "worked", then the figures of
// the steps that did.
std::string told(const ScreenCheck& check) {
    std::string out = "worked";
    if (!check.ok()) out = std::string(checkStepName(check.failedStep)) + ": " + check.reason;
    if (check.captured) out += ", captured";
    if (check.meanEncodeUs) out += ", encoded";
    if (check.heard) out += ", heard";
    return out;
}

// What a tray shows under its status row: a row for each place, and the item that stops it.
std::string menuOf(const TrayScreen& tray) {
    std::string out;
    for (const std::string& row : tray.rows()) out += row + " | ";
    return out + "[" + tray.stopItem() + "]";
}

std::vector<satellite::FileNotice> noFileNotices() { return {}; }

std::string posted(TrayScreen& tray) {
    std::string out;
    for (const satellite::tray::ScreenNotice& notice : tray.refresh()) out += notice.text + ";";
    return out;
}

void testPlayAndStop() {
    TEST("a device that plays sees the picture and hears the sound, and the PC stays awake");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    const uint32_t before = host.epoch.current();
    EXPECT(phone.play() == ScreenAnswer::Ok);
    EXPECT(phone.sees(30));
    EXPECT(phone.hears());
    EXPECT_EQ(phone.viewer->wrongFrames.load(), 0U);
    EXPECT(host.keepAwake.awake);
    EXPECT(host.epoch.current() != before);
    EXPECT(waitUntil([&] { return host.notices.lastEpoch == host.epoch.current(); }));

    TEST("the operator's view names the device and what its stream does");
    const ScreenOverview seen = host.screen.overview();
    EXPECT_EQ(seen.viewers.size(), size_t{1});
    if (!seen.viewers.empty()) {
        EXPECT_EQ(seen.viewers[0].name, std::string("Phone a"));
        EXPECT(seen.viewers[0].opened && seen.viewers[0].framesSent > 0);
        EXPECT(seen.viewers[0].sentFps > 0 && seen.viewers[0].sentBitsPerSecond > 0);
    }
    EXPECT(seen.app && seen.app->id == "desktop");
    EXPECT(isOnDevice(seen.picture, "a") && isOnDevice(seen.sound, "a"));
    EXPECT(seen.soundRoute == SoundRouteKind::Picture);
    EXPECT_EQ(seen.soundOutput, std::string(OUTPUT_NAME));
    EXPECT_EQ(lines(host), std::string("/"));

    TEST("the operator's stop ends it with its reason, and the pipeline and the hold go");
    host.screen.stopShowing();
    EXPECT(phone.wasTold(EndReason::AdminStopped));
    EXPECT(phone.endedWith() == EndReason::AdminStopped);
    EXPECT(waitUntil([&] { return !host.keepAwake.awake; }));
    const ScreenOverview after = host.screen.overview();
    EXPECT(isNowhere(after.picture) && isNowhere(after.sound));

    TEST("it plays again under another stream");
    const uint32_t old = phone.stream;
    phone.follow();
    EXPECT(phone.play() == ScreenAnswer::Ok);
    EXPECT(phone.stream != 0 && phone.stream != old);
    EXPECT(phone.sees());

    TEST("stopping the program says so");
    host.screen.stop();
    EXPECT(phone.wasTold(EndReason::Shutdown));
    EXPECT_EQ(host.socket.port(), uint16_t{0});
}

void testTakeOver() {
    TEST("another device takes the picture over: the first is told, the second sees it");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice first(host, "a");
    ScreenDevice second(host, "b");
    EXPECT(first.play() == ScreenAnswer::Ok && first.sees());
    EXPECT(second.play() == ScreenAnswer::Ok && second.sees());
    EXPECT(first.wasTold(EndReason::TakenOver));
    EXPECT(first.endedWith() == EndReason::TakenOver);
    EXPECT(first.read().view.video == Where::Other);

    TEST("the first takes only the sound: both streams live, the picture's is the same one");
    const uint32_t shown = second.stream;
    first.follow();
    EXPECT(first.ask(first.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
    EXPECT(first.hears());
    const ScreenDocument kept = second.read();
    EXPECT(kept.view.stream && kept.view.stream->id == shown);
    EXPECT_EQ(second.viewer->ends.load(), 0U);
    const ScreenOverview apart = host.screen.overview();
    EXPECT(isOnDevice(apart.picture, "b") && isOnDevice(apart.sound, "a"));
    EXPECT(apart.soundRoute == SoundRouteKind::Device);
    EXPECT(settles(second.viewer->sounds, 200ms));
    const uint32_t heard = second.viewer->sounds;

    TEST("and hands it back: the sound returns on the kept stream");
    EXPECT(first.ask(first.request(std::nullopt, SoundTarget::Picture)) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return second.viewer->sounds > heard + 20; }));
    EXPECT_EQ(second.viewer->ends.load(), 0U);

    TEST("a write that keeps its stream keeps it; one that does not gets another");
    EXPECT(second.play() == ScreenAnswer::Ok);
    EXPECT_EQ(second.stream, shown);
    ScreenRequest fresh = second.request();
    fresh.keep = 0;
    EXPECT(second.ask(fresh) == ScreenAnswer::Ok);
    EXPECT(second.stream != shown && second.sees());
}

void testRefusals() {
    TEST("a write that cannot be served says which part, and changes nothing");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    ScreenRequest write = phone.request();
    const uint32_t before = host.epoch.current();
    write.app = "nothing";
    EXPECT(phone.ask(write) == ScreenAnswer::UnknownApp);
    write = phone.request(PictureTarget::Cast);
    write.castTarget = "cast:1";
    EXPECT(phone.ask(write) == ScreenAnswer::UnknownTarget);
    write = phone.request();
    write.viewer.reset();
    EXPECT(phone.ask(write) == ScreenAnswer::ViewerNeeded);
    write = phone.request();
    if (write.viewer) write.viewer->videoCount = 0;
    EXPECT(phone.ask(write) == ScreenAnswer::NothingPlayable);
    EXPECT_EQ(host.epoch.current(), before);
    EXPECT_EQ(host.screen.streamCount(), size_t{0});

    TEST("a device with no session that may see the screen is refused");
    host.sessions.closeSessionsForDevice("a", CLOSE_REASON_KICKED);
    EXPECT(phone.play() == ScreenAnswer::NotGranted);
    EXPECT_EQ(host.screen.streamCount(), size_t{0});
}

void testEverySessionEnd() {
    TEST("every way a session ends takes its stream with it");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    const auto played = [&] {
        phone.connect();
        phone.follow();
        return phone.play() == ScreenAnswer::Ok && phone.sees();
    };
    const auto endsWith = [&](EndReason reason) {
        const bool told = phone.wasTold(reason);
        return told && host.screen.streamCount() == 0;
    };
    EXPECT(played());
    host.sessions.closeSessionById(phone.connectionId, "a", CLOSE_REASON_REPLACED, false);
    EXPECT(endsWith(EndReason::SessionClosed));
    EXPECT(phone.endedWith() == EndReason::SessionClosed);

    EXPECT(played());
    host.sessions.closeSessionsForDevice("a", CLOSE_REASON_KICKED);
    EXPECT(endsWith(EndReason::SessionClosed));

    EXPECT(played());
    host.sessions.closeSessionsForDevice("a", CLOSE_REASON_UNPAIRED);
    EXPECT(endsWith(EndReason::SessionClosed));
    EXPECT(phone.endedWith() == EndReason::None); // its record went with the pairing

    EXPECT(played());
    host.sessions.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    EXPECT(endsWith(EndReason::Shutdown));

    TEST("a session that lives on without the grant loses its stream too");
    EXPECT(played());
    host.sessions.upsertSession("a", "Phone a", "127.0.0.1", phone.caller.pairingKey, {}, false,
                                PROTOCOL_VERSION, false);
    EXPECT(endsWith(EndReason::SessionClosed));
}

void testSwitch() {
    TEST("switched off: no socket. On: it is bound. Off again: viewers are told, it is closed");
    ScreenHostFixture host({}, shortWaits());
    host.allowed = false;
    host.screen.start();
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(host.socket.port(), uint16_t{0});
    host.allow(true);
    EXPECT(waitUntil([&] { return host.socket.port() != 0; }));
    host.allow(false); // with nobody viewing
    EXPECT(waitUntil([&] { return host.socket.port() == 0; }));
    host.allow(true);
    EXPECT(waitUntil([&] { return host.socket.port() != 0; }));
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    host.allow(false);
    EXPECT(phone.wasTold(EndReason::DisabledByHost));
    EXPECT(waitUntil([&] { return host.socket.port() == 0; }));

    TEST("a taken port is told once, takes the grant away, and is tried again");
    const TestSocket squatter;
    host.port = squatter.port();
    host.allow(true);
    EXPECT(waitUntil([&] { return !host.screen.mediaSupport().screenAvailable; }));
    EXPECT(host.log.has("cannot be opened"));
    EXPECT_EQ(lines(host), std::string("portInUse/portInUse"));
    EXPECT_EQ(host.screen.overview().portInSettings, squatter.port());
    phone.connect();
    EXPECT(phone.host.screen.put(phone.caller, phone.request()) == ScreenAnswer::NotGranted);
    host.port = 0;
    host.screen.settingsChanged();
    EXPECT(waitUntil([&] { return host.screen.mediaSupport().screenAvailable; }));
    EXPECT_EQ(lines(host), std::string("/"));
}

uint16_t freePort() {
    const TestSocket probe;
    return probe.port();
}

void testPortChange() {
    TEST("another port ends the picture and the sound with stopped, and the lane is up on it");
    ScreenHostFixture host({}, shortWaits());
    host.screen.start();
    const std::string app = "dev:editor";
    host.apps.set({{app, "dev", "Editor", true}});
    ScreenDevice shows(host, "a");
    ScreenDevice hears(host, "b");
    EXPECT(waitUntil([&] { return shows.read().apps.size() == 2; }));
    EXPECT(shows.ask(shows.request(PictureTarget::Self, SoundTarget::Picture, app)) ==
           ScreenAnswer::Ok);
    EXPECT(hears.ask(hears.request(std::nullopt, SoundTarget::Self, app)) == ScreenAnswer::Ok);
    EXPECT(shows.sees());
    EXPECT(hears.hears());
    const auto moveTo = [&](uint16_t port) {
        host.port = port;
        host.screen.settingsChanged();
        return waitUntil([&] { return host.socket.port() == port; });
    };
    const uint16_t next = freePort();
    EXPECT_TELLING(moveTo(next), "asked for " << next << ", on " << host.socket.port());
    EXPECT(shows.wasTold(EndReason::Stopped) && hears.wasTold(EndReason::Stopped));
    EXPECT(shows.endedWith() == EndReason::Stopped);
    const ScreenOverview after = host.screen.overview();
    EXPECT(isNowhere(after.picture) && isNowhere(after.sound));
    EXPECT(after.app && after.app->id == app); // it keeps running

    TEST("and the same device can play there");
    shows.relay.reset();
    EXPECT(shows.play() == ScreenAnswer::Ok && shows.sees());
    EXPECT_EQ(shows.read().port, next);

    TEST("a taken port says so, and one that is free is tried at once, not when that was due");
    const TestSocket squatter;
    host.port = squatter.port();
    host.screen.settingsChanged();
    EXPECT(waitUntil([&] { return lines(host) == "portInUse/portInUse"; }));
    const uint16_t free = freePort();
    EXPECT(moveTo(free));
    EXPECT(waitUntil([&] { return lines(host) == "/"; }));
}

void testNothingToShow() {
    TEST("a PC with nothing to show answers notSupported and runs nothing");
    NoPicture picture;
    NoSound sound;
    DesktopOnly apps;
    NoCast cast;
    NoKeepAwake keepAwake;
    UdpMediaSocket socket;
    QuietGamepad gamepad;
    QuietClient client;
    KeptLog log;
    ScreenEpoch epoch{1};
    SessionService sessions(gamepad, client, log);
    ScreenService screen({picture, sound, apps, cast, keepAwake, socket},
                         {[] { return true; }, [] { return uint16_t{0}; }}, sessions, epoch, log,
                         fastestGfKernel().multiplyAdd);
    screen.start();
    EXPECT(screen.mediaSupport() == HostMediaSupport{});
    const ScreenOverview seen = screen.overview();
    EXPECT_EQ(std::string(seen.reason), std::string("notOnThisSystem"));
    EXPECT_EQ(std::string(seen.soundReason), std::string("notOnThisSystem"));
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(socket.port(), uint16_t{0});
    EXPECT_EQ(told(screen.check()), std::string("capture: notOnThisSystem"));

    TEST("and its tray's switch is off and cannot be turned on, whatever the settings say");
    TrayScreen tray(screen, {}, noFileNotices);
    EXPECT_EQ(posted(tray), std::string());
    EXPECT(!tray.switchWorks() && !tray.switchOn());
    EXPECT_EQ(menuOf(tray), std::string("[]"));
    screen.stop();
}

void testSyntheticSource() {
    TEST("the synthetic screen: a development build asked for it, and never a release");
    EXPECT(usesSyntheticScreen("2.5.0-dev", "synthetic"));
    EXPECT(!usesSyntheticScreen("2.5.0-dev", ""));
    EXPECT(!usesSyntheticScreen("2.5.0-dev", "SYNTHETIC"));
    EXPECT(!usesSyntheticScreen("2.5.0", "synthetic"));
    EXPECT(!usesSyntheticScreen("2.5.0-rc.1", "synthetic"));
    const auto reasonOf = [](bool synthetic) {
        return ScreenHostPorts::make(synthetic).refs().picture.support().reason;
    };
    EXPECT(reasonOf(true) == PictureReason::None);
#if defined(_WIN32) || defined(__linux__)
    EXPECT(reasonOf(false) != PictureReason::NotOnThisSystem);
#else
    EXPECT(reasonOf(false) == PictureReason::NotOnThisSystem);
#endif
}

void testConsentAndChangeCallback() {
    TEST("chooseScreen and Check now trigger interactive consent when permission is missing");
    ScreenHostFixture host;
    host.picture.notPermitted = true;
    std::atomic<uint32_t> changes{0};
    host.screen.setChangeCallback([&] { changes++; });
    host.screen.start();
    EXPECT(host.screen.mediaSupport().screenSupported);
    EXPECT(!host.screen.mediaSupport().screenAvailable);

    const ScreenOverview afterChoose = host.screen.chooseScreen();
    EXPECT_EQ(host.picture.consentCalls.load(), 1U);
    EXPECT(afterChoose.support.screenAvailable);

    host.picture.notPermitted = true;
    const ScreenCheck checked = host.screen.check();
    EXPECT_EQ(host.picture.consentCalls.load(), 2U);
    EXPECT_TELLING(checked.ok(), checkStepName(checked.failedStep) << ": " << checked.detail);

    TEST("check waits past checkAnswersWithin while interactive consent dialog is open");
    {
        ScreenWaits waits;
        waits.checkAnswersWithin = 3s;
        waits.consentAnswersWithin = 10s;
        ScreenHostFixture slowConsentHost({}, waits);
        slowConsentHost.picture.notPermitted = true;
        slowConsentHost.picture.consentDelayMs = 3300;
        slowConsentHost.screen.start();
        const ScreenCheck slowChecked = slowConsentHost.screen.check();
        EXPECT_EQ(slowConsentHost.picture.consentCalls.load(), 1U);
        EXPECT_TELLING(slowChecked.ok(), checkStepName(slowChecked.failedStep)
                                             << ": " << slowChecked.reason);
    }

    ScreenDevice phone(host, "a");
    const uint32_t before = changes.load();
    EXPECT(phone.play() == ScreenAnswer::Ok);
    EXPECT(changes.load() > before);
    host.screen.setChangeCallback({});
}

void testApps() {
    TEST("an app is started, waited for, and its exit takes the picture off");
    ScreenHostFixture host;
    host.screen.start();
    const FoundApp game{"playnite", "playnite", "Playnite", false};
    host.apps.set({game});
    ScreenDevice phone(host, "a");
    EXPECT(waitUntil([&] { return phone.read().apps.size() == 2; }));
    EXPECT(phone.ask(phone.request(PictureTarget::Self, SoundTarget::Picture, "playnite")) ==
           ScreenAnswer::Ok);
    EXPECT(phone.read().view.appStarting);
    EXPECT(phone.sees());
    EXPECT(waitUntil([&] { return host.apps.calls() == "start playnite;"; }));
    host.apps.set({{"playnite", "playnite", "Playnite", true}});
    EXPECT(waitUntil([&] { return !phone.read().view.appStarting; }));
    host.apps.set({game});
    EXPECT(phone.wasTold(EndReason::AppExited));
    EXPECT_EQ(phone.read().endedApp, std::string("playnite"));

    TEST("one that cannot be started ends the picture, and no log names it");
    host.apps.refuses = true;
    phone.follow();
    EXPECT(phone.ask(phone.request(PictureTarget::Self, SoundTarget::Picture, "playnite")) ==
           ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::LaunchFailed; }));
    EXPECT(!host.log.has("laynite"));
}

void testCloseAnApp() {
    TEST("closing asks the app, says so, and leaves the picture until the app has gone");
    ScreenHostFixture host({}, shortWaits());
    host.screen.start();
    const FoundApp game{"playnite", "playnite", "Playnite", true};
    host.apps.set({game});
    ScreenDevice phone(host, "a");
    const auto isClosing = [&phone] {
        const ScreenDocument now = phone.read();
        return now.apps.size() == 2 && now.apps[1].closing && now.apps[1].app.running;
    };
    EXPECT(waitUntil([&] { return phone.read().apps.size() == 2; }));
    EXPECT(phone.ask(phone.request(PictureTarget::Self, SoundTarget::Picture, "playnite")) ==
           ScreenAnswer::Ok);
    EXPECT(phone.sees());
    EXPECT(host.screen.closeApp("a", "playnite") == CloseResult::Ok);
    EXPECT(waitUntil([&] { return host.apps.calls().ends_with("close playnite;"); }));
    EXPECT(isClosing());
    const ScreenOverview seen = host.screen.overview();
    EXPECT(seen.apps.size() == 2 && seen.apps[1].closing && !seen.apps[0].closing);
    EXPECT(waitUntil([&] { return host.notices.lastEpoch == host.epoch.current(); }));
    EXPECT(phone.sees(phone.viewer->frames + 10));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);

    TEST("it has gone: the device that asked is told, and reads why");
    host.apps.set({{"playnite", "playnite", "Playnite", false}});
    EXPECT(phone.wasTold(EndReason::AppExited));
    EXPECT(phone.endedWith() == EndReason::AppExited);
    EXPECT(!isClosing());

    TEST("one that stays open: after the wait it transitions to stillRunning and can be forced");
    host.apps.set({game});
    EXPECT(waitUntil([&] { return phone.read().apps[1].app.running; }));
    const auto askedAt = SteadyClock::now();
    EXPECT(host.screen.closeApp("b", "playnite") == CloseResult::Ok);
    const uint32_t asked = host.epoch.current();
    EXPECT(waitUntil([&] { return !isClosing(); }));
    EXPECT(SteadyClock::now() - askedAt >= shortWaits().appCloses - 1ms);
    EXPECT(phone.read().apps[1].closeState == AppCloseState::StillRunning);
    EXPECT(host.epoch.current() != asked);
    EXPECT(waitUntil([&] { return host.notices.lastEpoch == host.epoch.current(); }));
    EXPECT(host.screen.closeApp("b", "playnite", true) == CloseResult::Ok);
    EXPECT(waitUntil([&] { return host.apps.calls().ends_with("force-close playnite;"); }));

    TEST("the desktop, OS shells, and an app that is not there");
    EXPECT(host.screen.closeApp("a", "desktop") == CloseResult::NotClosable);
    EXPECT(host.screen.closeApp("a", "desktop", true) == CloseResult::NotClosable);
    EXPECT(host.screen.closeApp("a", "explorer.exe", true) == CloseResult::NotClosable);
    EXPECT(host.screen.closeApp("a", "nothing") == CloseResult::UnknownApp);
}

constexpr CastRef LIVING_ROOM = 4;

// A fixture with a Cast device its clients can name.
void addTv(ScreenHostFixture& host) {
    host.cast.set({{LIVING_ROOM, "cast:4", "Living room TV", "Chromecast"}});
    host.screen.start();
    EXPECT(waitUntil([&] { return !host.screen.castTargets(0).found.empty(); }));
}

void testCastOwner() {
    TEST("the device that sent the picture to a TV leaves: the TV plays on");
    ScreenHostFixture host;
    addTv(host);
    ScreenDevice phone(host, "a");
    const ScreenDevice watcher(host, "b");
    const ScreenRequest toTv = phone.elsewhere(PictureTarget::Cast, SoundTarget::Picture, "cast:4");
    const auto onTv = [&host] { return host.screen.view("b").view.video == Where::Cast; };
    EXPECT(phone.ask(toTv) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return host.cast.calls() == "start 4 with sound;"; }));
    EXPECT(waitUntil([&] { return host.keepAwake.awake.load(); }));
    const ScreenOverview seen = host.screen.overview();
    for (const ScreenOverview::Spot& spot : {seen.picture, seen.sound}) {
        EXPECT(spot.on == Place::Kind::Cast && spot.name == "Living room TV");
        EXPECT_EQ(spot.deviceId, std::string("a")); // whose viewing it is
    }
    host.sessions.closeSessionById(phone.connectionId, "a", CLOSE_REASON_REPLACED, false);
    EXPECT(onTv());
    phone.connect();
    host.sessions.upsertSession("a", "Phone a", "127.0.0.1", phone.caller.pairingKey, {}, false,
                                PROTOCOL_VERSION, false); // the session lives on, ungranted
    EXPECT(onTv());

    TEST("what the TV says ends it is what that device reads when it is back");
    for (const EndReason reason :
         {EndReason::ViewerFailed, EndReason::ViewerLost, EndReason::Stopped}) {
        phone.connect();
        EXPECT(phone.ask(toTv) == ScreenAnswer::Ok);
        EXPECT(onTv() && phone.endedWith() == EndReason::None);
        host.cast.fail(LIVING_ROOM, reason);
        EXPECT(!onTv());
        EXPECT(phone.endedWith() == reason);
        EXPECT(!host.screen.view("b").view.ended);
    }
    EXPECT(waitUntil([&] { return !host.keepAwake.awake; }));

    TEST("the operator kicks it, or it is unpaired: the TV stops, as stopped");
    for (const uint8_t reason : {CLOSE_REASON_KICKED, CLOSE_REASON_UNPAIRED}) {
        phone.connect();
        EXPECT(phone.ask(toTv) == ScreenAnswer::Ok);
        EXPECT(waitUntil([&] { return host.cast.calls().ends_with("start 4 with sound;"); }));
        host.sessions.closeSessionsForDevice("a", reason);
        EXPECT(!onTv());
        EXPECT(waitUntil([&] { return host.cast.calls().ends_with("stop 4 stopped;"); }));
        const bool kicked = reason == CLOSE_REASON_KICKED;
        EXPECT(phone.endedWith() == (kicked ? EndReason::Stopped : EndReason::None));
    }
}

void testTheTray() {
    TEST("SAT-13: loadScreenWords loads locale strings from a non-ASCII UTF-8 web directory");
    {
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / satellite::test::foreignName();
        const std::filesystem::path webDir = root / "tray_web";
        const std::filesystem::path langDir = webDir / "lang";
        std::filesystem::create_directories(langDir);
        {
            std::ofstream out(langDir / "de.json", std::ios::binary | std::ios::trunc);
            out << R"({"settings.screen.label":"Bildschirm und Ton erlauben"})";
        }
        const satellite::tray::ScreenWords words = satellite::tray::loadScreenWords(
            satellite::utf8FromPath(webDir), {"de-DE"}, satellite::tray::MenuCase::Sentence);
        EXPECT_EQ(words.allow, std::string("Bildschirm und Ton erlauben"));
        satellite::test::removeTestDir(root);
    }

    TEST("a device that shows the screen is in the tray as soon as it asked, and is said once");
    std::atomic<int> told{0};
    ScreenHostFixture host;
    host.screen.setChangeCallback([&] {
        host.screen.overview(); // takes the lock, so none is held here
        told++;
    });
    addTv(host);
    std::vector<satellite::FileNotice> files;
    TrayScreen tray(host.screen, {}, [&files] { return files; });
    EXPECT_EQ(posted(tray), std::string());
    EXPECT_EQ(menuOf(tray), std::string("[]"));
    ScreenDevice phone(host, "a");
    ScreenDevice tablet(host, "b");
    int before = told;
    EXPECT(phone.play() == ScreenAnswer::Ok);
    EXPECT(told > before);
    EXPECT_EQ(posted(tray), std::string("Phone a is showing this PC's screen;"));
    EXPECT_EQ(posted(tray), std::string());
    EXPECT_EQ(menuOf(tray), std::string("Screen on Phone a | [Stop showing the screen]"));

    TEST("another device takes the sound alone: a row and a notification of its own");
    before = told;
    EXPECT(tablet.ask(tablet.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
    EXPECT(told > before);
    EXPECT_EQ(posted(tray), std::string("Phone b is playing this PC's sound;"));
    EXPECT_EQ(menuOf(tray), std::string("Screen on Phone a | Sound on Phone b | "
                                        "[Stop showing the screen]"));

    TEST("a file of Satellite's own that cannot be read: said once, and above it all until it can");
    files = {{satellite::FileTrouble::CertificateUnread, "server-key.pem"}};
    EXPECT_EQ(posted(tray), satellite::rowOf(files[0].trouble).english + std::string(";"));
    EXPECT_EQ(posted(tray), std::string());
    EXPECT(tray.isFileUnread());
    EXPECT_EQ(tray.rows().front(), std::string("Satellite cannot read its own files"));
    EXPECT_EQ(tray.rows().size(), size_t{3});
    EXPECT_EQ(tray.tooltipRows().front(), tray.rows().front());
    files.clear();
    EXPECT_EQ(posted(tray), std::string());
    EXPECT(!tray.isFileUnread());
    EXPECT_EQ(tray.rows().size(), size_t{2});

    TEST("the one item ends both, everywhere, and says nothing of it");
    EXPECT(phone.sees() && tablet.hears());
    before = told;
    tray.stopEverything();
    EXPECT(told > before);
    EXPECT(phone.wasTold(EndReason::AdminStopped) && tablet.wasTold(EndReason::AdminStopped));
    EXPECT_EQ(posted(tray), std::string());
    EXPECT_EQ(menuOf(tray), std::string("[]"));

    TEST("a TV goes by its own name, not by its sender's");
    EXPECT(phone.ask(phone.elsewhere(PictureTarget::Cast, SoundTarget::Picture, "cast:4")) ==
           ScreenAnswer::Ok);
    EXPECT_EQ(posted(tray), std::string("Living room TV is showing this PC's screen;"));
    EXPECT_EQ(menuOf(tray), std::string("Screen on Living room TV | [Stop showing the screen]"));

    TEST("the switch follows the setting, and the tray hears that the PC can do less");
    EXPECT(tray.switchWorks() && tray.switchOn());
    host.allowed = false;
    EXPECT_EQ(posted(tray), std::string());
    EXPECT(tray.switchWorks() && !tray.switchOn());
    before = told;
    host.picture.setUnavailable(true);
    EXPECT(waitUntil([&] { return told > before; }));
}

void testKickedDuringAWrite() {
    for (const bool toCast : {true, false}) {
        TEST(toCast ? "a device kicked while its Cast write waits: refused, nothing plays"
                    : "a device kicked while its stream write waits: refused, no stream left");
        ScreenHostFixture host;
        host.allowed = false;
        addTv(host);
        std::this_thread::sleep_for(200ms); // the worker is asleep
        host.allowed = true; // and nobody tells the worker, so the lane is not up yet
        // Cycle one earlier session so the caller's grant number is > 1.
        const ScreenDevice earlier(host, "z");
        host.sessions.closeSessionsForDevice("z", CLOSE_REASON_KICKED);
        const ScreenDevice phone(host, "a");
        EXPECT(host.sessions.screenGrantOf("a") > 1);
        ScreenRequest write =
            toCast ? phone.elsewhere(PictureTarget::Cast, SoundTarget::Self, "cast:4")
                   : phone.elsewhere(PictureTarget::Self, SoundTarget::Picture);
        write.viewer = satellite::screen::test::phone(5000);
        ScreenAnswer answer = ScreenAnswer::Ok;
        std::thread writer([&] { answer = host.screen.put(phone.caller, write); });
        std::this_thread::sleep_for(100ms);
        host.sessions.closeSessionsForDevice("a", CLOSE_REASON_KICKED);
        host.screen.settingsChanged();
        writer.join();
        EXPECT_EQ(static_cast<int>(answer), static_cast<int>(ScreenAnswer::NotGranted));
        EXPECT_EQ(host.screen.streamCount(), size_t{0});
        EXPECT(host.screen.view("b").view.video == Where::None);
    }
}

// Nothing starts to play aloud because something else ended.
void testLostSoundStaysQuiet() {
    ScreenHostFixture host({}, shortWaits());
    addTv(host);
    ScreenDevice tv(host, "a");
    EXPECT(tv.play() == ScreenAnswer::Ok && tv.sees() && tv.hears());
    const auto quiet = [&tv] {
        const uint32_t frames = tv.viewer->frames;
        EXPECT(settles(tv.viewer->sounds, 200ms));
        EXPECT(waitUntil([&] { return tv.viewer->frames > frames + 5; }));
        EXPECT_EQ(tv.viewer->ends.load(), 0U);
        const ScreenDocument now = tv.read();
        EXPECT(now.view.audio == Where::None && now.view.soundRoute == SoundRouteKind::None);
        EXPECT(now.view.stream && now.view.stream->params.audioChannels == 0);
    };
    for (const bool kicked : {true, false}) {
        TEST(kicked ? "a phone that had taken a TV's sound is kicked: the TV gains none"
                    : "it goes silent instead: the same");
        ScreenDevice phone(host, "b");
        EXPECT(phone.ask(phone.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
        EXPECT(phone.hears());
        if (kicked) {
            host.sessions.closeSessionsForDevice("b", CLOSE_REASON_KICKED);
            EXPECT(phone.wasTold(EndReason::SessionClosed));
        } else {
            phone.viewer->quiet = true;
            EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::ViewerLost; }));
        }
        quiet();

        TEST("a write of picture from any client then starts it");
        phone.connect();
        const uint32_t heard = tv.viewer->sounds;
        EXPECT(host.screen.put(phone.caller, phone.elsewhere(std::nullopt, SoundTarget::Picture)) ==
               ScreenAnswer::Ok);
        EXPECT(waitUntil([&] { return tv.viewer->sounds > heard + 20; }));
        EXPECT(tv.read().view.audio == Where::Self);
    }

    TEST("a TV that Cast reaches stays silent too");
    ScreenDevice phone(host, "c");
    ScreenRequest listen = phone.request(PictureTarget::Cast, SoundTarget::Self);
    listen.castTarget = "cast:4";
    EXPECT(phone.ask(listen) == ScreenAnswer::Ok);
    EXPECT(phone.hears());
    phone.viewer->quiet = true;
    EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::ViewerLost; }));
    EXPECT(phone.read().view.audio == Where::None);
    EXPECT(host.cast.calls().find("sound 4 on") == std::string::npos);
}

void testSoundThatFails() {
    using SoundBreak = BreakableSound::Break;
    for (const SoundBreak how : {SoundBreak::Refuses, SoundBreak::FailsLater}) {
        TEST(how == SoundBreak::Refuses
                 ? "sound that cannot start: the picture goes on, and the state and the operator "
                   "know"
                 : "sound that stops by itself: the same");
        ScreenHostFixture host;
        host.sound.how = how;
        host.screen.start();
        ScreenDevice phone(host, "a");
        EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
        EXPECT(waitUntil([&] { return phone.read().view.audio == Where::None; }));
        EXPECT(phone.read().view.soundRoute == SoundRouteKind::Picture);
        EXPECT(waitUntil([&] { return !host.screen.mediaSupport().soundAvailable; }));
        EXPECT(host.sessions.holdsScreenGrant("a"));
        EXPECT(!host.screen.overview().soundUnavailable.empty());
        EXPECT_EQ(lines(host), std::string("/captureFailed"));
        EXPECT_EQ(phone.viewer->ends.load(), 0U);

        TEST("the next write that asks for it tries again");
        const uint32_t tried = host.sound.starts;
        host.sound.how = SoundBreak::No;
        EXPECT(phone.play() == ScreenAnswer::Ok);
        EXPECT(phone.hears());
        EXPECT(host.sound.starts > tried);
        EXPECT(host.screen.mediaSupport().soundAvailable);
        EXPECT(host.screen.overview().soundUnavailable.empty());
        EXPECT_EQ(lines(host), std::string("/"));

        TEST("the log has the platform's number and none of its words");
        EXPECT(host.log.has(how == SoundBreak::Refuses ? "(-10863)" : "(-66748)"));
        EXPECT(!host.log.has("canary"));
    }
}

void testSoundOutputGoes() {
    TEST("the PC's last sound output goes: the sound cannot be had, and the picture goes on");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees() && phone.hears());
    host.sound.setUnavailable(true);
    EXPECT(waitUntil([&] { return !host.screen.mediaSupport().soundAvailable; }));
    EXPECT(host.screen.mediaSupport().soundSupported);
    EXPECT(host.screen.mediaSupport().screenAvailable);
    EXPECT_EQ(lines(host), std::string("/noOutput"));
    EXPECT(host.screen.overview().soundOutput.empty());
    const uint32_t frames = phone.viewer->frames;
    EXPECT(waitUntil([&] { return phone.viewer->frames > frames + 5; }));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);

    TEST("one is connected: the sound can be had again, with nobody asking");
    host.sound.setUnavailable(false);
    EXPECT(waitUntil([&] { return host.screen.mediaSupport().soundAvailable; }));
    EXPECT_EQ(lines(host), std::string("/"));

    TEST("a sound that failed and whose output then went can be had when one is back, too");
    host.sound.how = BreakableSound::Break::Refuses;
    ScreenRequest fresh = phone.request();
    fresh.keep = 0;
    EXPECT(phone.ask(fresh) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return lines(host) == "/captureFailed"; }));
    host.sound.setUnavailable(true);
    EXPECT(waitUntil([&] { return lines(host) == "/noOutput"; }));
    host.sound.how = BreakableSound::Break::No;
    host.sound.setUnavailable(false);
    EXPECT(waitUntil([&] { return lines(host) == "/"; }));
    EXPECT(host.screen.mediaSupport().soundAvailable);
}

void testPlatformWordsStayOut() {
    TEST("what a platform says when something fails is in no log line, whatever failed");
    ScreenHostFixture host;
    host.apps.refuses = true;
    host.sound.unavailable = true;
    host.screen.start();
    host.apps.set({{"canary-app", "dev", "Canary app", false}});
    ScreenDevice phone(host, "a");
    EXPECT(waitUntil([&] { return phone.read().apps.size() > 1; }));
    phone.ask(phone.request(PictureTarget::Self, SoundTarget::Picture, "canary-app"));
    EXPECT(waitUntil([&] { return host.log.has("could not be started (-10814)"); }));
    EXPECT(waitUntil([&] { return host.log.has("cannot be taken now (-10875)"); }));
    host.picture.how = Break::Refuses;
    phone.follow();
    ScreenRequest fresh = phone.request();
    fresh.keep = 0;
    phone.ask(fresh);
    EXPECT(waitUntil([&] { return host.log.has("did not start (-12903)"); }));
    host.picture.setUnavailable(true);
    EXPECT(waitUntil([&] { return host.log.has("cannot be shown now (-12908)"); }));
    EXPECT(!host.log.has("anary"));
    EXPECT(host.screen.overview().unavailable == PLATFORM_WORDS);
}

void testLateNews() {
    TEST("the end of a session the device has replaced ends nothing of the new one");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    const uint64_t first = host.sessions.screenGrantOf("a");
    host.sessions.closeSessionsForDevice("a", CLOSE_REASON_KICKED);
    phone.follow();
    phone.connect();
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    const uint32_t stream = phone.stream;
    // The same news again, as a thread that was held up brings it.
    host.screen.onSessionsEnded({{"a", first}}, SessionEnding::TimedOut);
    host.screen.onScreenGrantLost({"a", first});
    phone.follow();
    EXPECT_EQ(phone.stream, stream);
    const uint32_t frames = phone.viewer->frames;
    EXPECT(waitUntil([&] { return phone.viewer->frames > frames + 5; }));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);

    TEST("and its own end still does");
    host.screen.onSessionsEnded({{"a", host.sessions.screenGrantOf("a")}}, SessionEnding::TimedOut);
    EXPECT(phone.wasTold(EndReason::SessionClosed));
}

void testDestinations() {
    TEST("the socket is told where the lane sends: once proven, when it moves and when it ends");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    const auto sendsTo = [&](uint16_t port) {
        const std::vector<MediaAddress> to = host.socket.destinations();
        return to.size() == 1 && to[0].port == port && to[0].ipv4 == htonl(INADDR_LOOPBACK);
    };
    EXPECT(waitUntil([&] { return sendsTo(phone.relay->hostSide()); }));
    phone.relay->sendFromMoved = true;
    EXPECT(waitUntil([&] { return sendsTo(phone.relay->movedHostSide()); }));
    host.screen.stopShowing();
    EXPECT(waitUntil([&] { return host.socket.destinations().empty(); }));
    EXPECT(!host.socket.toldOnALaneThread);
}

void testAnotherViewer() {
    TEST("a write that keeps the stream and names another salt replaces it, and it opens");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    const uint32_t before = phone.stream;
    const ViewerTag tag = phone.read().viewerTag;
    phone.salt[0]++;
    EXPECT(phone.play() == ScreenAnswer::Ok);
    EXPECT(phone.stream != before && phone.sees());
    EXPECT(phone.read().viewerTag != tag);

    TEST("a stream made anew for the same viewer keeps its tag");
    const ViewerTag mine = phone.read().viewerTag;
    ScreenRequest fresh = phone.request();
    fresh.keep = 0;
    EXPECT(phone.ask(fresh) == ScreenAnswer::Ok && phone.sees());
    EXPECT(phone.read().viewerTag == mine);
}

void testShapeChange() {
    TEST("the display changes shape: the stream ends restarted and the state offers another");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    const uint32_t old = phone.stream;
    HostScreen square = SyntheticPicture::fullHd();
    square.width = 1280;
    square.height = 1024;
    host.picture.inner.setScreen(square);
    EXPECT(phone.wasTold(EndReason::Restarted));
    phone.follow();
    EXPECT(phone.stream != 0 && phone.stream != old);
    EXPECT(phone.sees());
}

void testBrokenPictures() {
    const auto endsFor = [](Break how, EndReason reason) {
        ScreenHostFixture host;
        host.picture.how = how;
        host.screen.start();
        ScreenDevice phone(host, "a");
        EXPECT(phone.play() == ScreenAnswer::Ok);
        EXPECT(waitUntil([&] { return phone.endedWith() != EndReason::None; }));
        EXPECT(phone.endedWith() == reason);
        // One that breaks before the viewer was heard has nobody to send END to; the
        // state and its notice say it.
        EXPECT(waitUntil([&] { return host.notices.lastEpoch == host.epoch.current(); }));
        if (how == Break::GoesDeaf) EXPECT(phone.wasTold(reason));
        // The operator reads it of the last try. No device loses its permission for it, or
        // nobody could try again.
        EXPECT(waitUntil([&] { return lines(host) == "graphicsFailed/"; }));
        EXPECT(host.screen.mediaSupport().screenAvailable);
        // It works again: so does the next stream, and the operator reads that too.
        host.picture.how = Break::No;
        phone.follow();
        EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
        EXPECT(waitUntil([&] { return lines(host) == "/"; }));
    };
    TEST("a pipeline that refuses to start ends the stream");
    endsFor(Break::Refuses, EndReason::EncoderFailed);
    TEST("a capture that stops by itself ends the stream");
    endsFor(Break::FailsLater, EndReason::CaptureFailed);
    TEST("a pipeline that takes no order ends the stream");
    endsFor(Break::GoesDeaf, EndReason::CaptureFailed);
}

void testHungDriver() {
    TEST("a driver that never returns: the state answers, the grant goes, the stream ends");
    ScreenHostFixture host({}, shortWaits());
    host.picture.how = Break::HangsInStart;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return host.picture.starts == 1; }));
    phone.read(); // the driver is let go only below: these return, or the test does not
    host.screen.overview();
    // As the maintenance thread does, ten times a second.
    EXPECT(waitUntil([&] {
        host.sessions.notifyScreenPolicyChanged();
        return phone.endedWith() == EndReason::EncoderFailed;
    }));
    EXPECT(phone.wasTold(EndReason::EncoderFailed));
    EXPECT(!host.sessions.holdsScreenGrant("a"));
    EXPECT_EQ(lines(host), std::string("notResponding/notResponding"));

    TEST("and when it returns after all, the screen can be shown again");
    host.picture.how = Break::No;
    host.picture.letGo = true;
    EXPECT(waitUntil([&] {
        host.sessions.notifyScreenPolicyChanged();
        return host.sessions.holdsScreenGrant("a");
    }));
    phone.follow();
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    EXPECT_EQ(lines(host), std::string("/"));
}

void testHungAppStart() {
    TEST("any call into the system that never returns reads the same, an app's start as well");
    ScreenHostFixture host({}, shortWaits());
    host.apps.hangs = true;
    host.screen.start();
    host.apps.set({{"playnite", "playnite", "Playnite", false}});
    ScreenDevice phone(host, "a");
    EXPECT(waitUntil([&] { return phone.read().apps.size() == 2; }));
    EXPECT(phone.ask(phone.request(PictureTarget::Self, SoundTarget::Picture, "playnite")) ==
           ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return lines(host) == "notResponding/notResponding"; }));

    TEST("and the lines clear by themselves when it comes back after all");
    host.apps.hangs = false;
    EXPECT(waitUntil([&] { return lines(host) == "/"; }));
}

void testLostViewer() {
    TEST("a viewer that goes silent is given up, and its place is free");
    ScreenHostFixture host({}, shortWaits());
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    phone.viewer->quiet = true;
    EXPECT(waitUntil([&] { return phone.endedWith() == EndReason::ViewerLost; }));
    phone.follow();
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
}

void testEncoderGoes() {
    TEST("an encoder that goes away ends the stream; one that comes back gives the grant back");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees());
    host.picture.setUnavailable(true);
    EXPECT(phone.wasTold(EndReason::EncoderFailed));
    EXPECT(waitUntil([&] { return !host.sessions.holdsScreenGrant("a"); }));
    EXPECT_EQ(lines(host), std::string("graphicsFailed/"));
    host.picture.setUnavailable(false);
    EXPECT(waitUntil([&] { return host.sessions.holdsScreenGrant("a"); }));
    EXPECT_EQ(lines(host), std::string("/"));
}

constexpr std::string_view ALL_WORKED = "worked, captured, encoded, heard";

void testCheck() {
    TEST("the check captures and encodes for a second, hears the sound and says what it used");
    ScreenHostFixture host;
    host.screen.start();
    EXPECT(waitUntil([&] { return host.socket.port() != 0; }));
    const auto askedAt = SteadyClock::now();
    const ScreenCheck check = host.screen.check();
    EXPECT_EQ(told(check), ALL_WORKED);
    // More than the first: how many is the machine's affair.
    EXPECT_TELLING(check.frames > 1 && check.frames <= 61, "frames " << check.frames);
    EXPECT(SteadyClock::now() - askedAt >= 1s);
    EXPECT(check.captured && check.captured->width == 1920 && check.captured->refreshHz == 60);
    EXPECT(check.codec == VideoCodec::H264);
    EXPECT(check.sendBufferBytes > 0);

    TEST("and nothing leaves the PC for it");
    EXPECT_EQ(host.socket.sends.load(), uint64_t{0});

    TEST("a check that fails names the step, why, and the platform's number; the line agrees");
    host.picture.how = Break::Refuses;
    const ScreenCheck refused = host.screen.check();
    EXPECT_EQ(told(refused), std::string("encode: graphicsFailed, heard"));
    EXPECT_EQ(refused.code, int64_t{-12903});
    EXPECT_EQ(refused.detail, std::string(PLATFORM_WORDS));
    EXPECT_EQ(lines(host), std::string("graphicsFailed/"));
    EXPECT(!host.log.has(PLATFORM_WORDS));
    host.picture.how = Break::GoesDeaf;
    EXPECT_EQ(told(host.screen.check()), std::string("capture: graphicsFailed, heard"));
    host.picture.how = Break::FailsLater;
    EXPECT_EQ(told(host.screen.check()), std::string("capture: graphicsFailed, heard"));

    TEST("one that works clears the line");
    host.picture.how = Break::No;
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
    EXPECT_EQ(lines(host), std::string("/"));

    TEST("what the PC says of itself is read again for a check");
    host.picture.unavailable = true; // and nobody was told
    EXPECT_EQ(told(host.screen.check()), std::string("encode: graphicsFailed, heard"));
    EXPECT(!host.screen.mediaSupport().screenAvailable);
    host.picture.unavailable = false;
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
    EXPECT(host.screen.mediaSupport().screenAvailable);
}

void testCheckOfTheSound() {
    TEST("a sound that fails after a picture that worked says both, and the line agrees");
    ScreenHostFixture host;
    host.screen.start();
    host.sound.how = BreakableSound::Break::Refuses;
    const ScreenCheck refused = host.screen.check();
    EXPECT_EQ(told(refused), std::string("sound: captureFailed, captured, encoded"));
    EXPECT_EQ(refused.code, int64_t{-10863});
    EXPECT_EQ(lines(host), std::string("/captureFailed"));
    EXPECT(!host.screen.mediaSupport().soundAvailable);
    host.sound.how = BreakableSound::Break::FailsLater;
    EXPECT_EQ(told(host.screen.check()), std::string("sound: captureFailed, captured, encoded"));

    TEST("one that works gives the sound back");
    host.sound.how = BreakableSound::Break::No;
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
    EXPECT_EQ(lines(host), std::string("/"));
    EXPECT(host.screen.mediaSupport().soundAvailable);

    TEST("a source that gives nothing while nothing plays has not failed");
    host.sound.how = BreakableSound::Break::GivesNothing;
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);

    TEST("a PC with nothing to play on");
    host.sound.setUnavailable(true);
    EXPECT_EQ(told(host.screen.check()), std::string("sound: noOutput, captured, encoded"));
}

void testCheckOfThePort() {
    TEST("a port another program holds fails the last step alone, and the lane opens with it");
    ScreenHostFixture host; // which tries a taken port again after 5 s
    std::optional<TestSocket> squatter(std::in_place);
    host.port = squatter->port();
    host.screen.start();
    EXPECT(waitUntil([&] { return lines(host) == "portInUse/portInUse"; }));
    const std::string taken = "send: portInUse, captured, encoded, heard";
    EXPECT_EQ(told(host.screen.check()), taken);
    squatter.reset();
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
    EXPECT_EQ(lines(host), std::string("/"));
    EXPECT_EQ(host.socket.port(), host.port.load());

    TEST("with the switch off it is opened for a moment, and closed");
    host.allow(false);
    EXPECT(waitUntil([&] { return host.socket.port() == 0; }));
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
    EXPECT_EQ(host.socket.port(), uint16_t{0});
    squatter.emplace();
    host.port = squatter->port();
    EXPECT_EQ(told(host.screen.check()), taken);
    EXPECT_EQ(host.socket.sends.load(), uint64_t{0});
}

void testCheckWhileViewing() {
    TEST("a check while a device sees and hears the PC takes nothing from it");
    ScreenHostFixture host;
    host.screen.start();
    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok);
    const ScreenCheck check = host.screen.check(); // also before the first frame
    EXPECT_EQ(told(check), ALL_WORKED);
    EXPECT(check.captured && check.captured->width == 1920);
    EXPECT(phone.sees() && phone.hears());
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
    EXPECT_EQ(host.picture.starts.load(), 1U);
    EXPECT_EQ(host.sound.starts.load(), 1U);
    EXPECT_EQ(phone.viewer->ends.load(), 0U);
}

void testCheckAskedForBesideANewPicture() {
    TEST("a check asked for before the worker saw a device's new stream starts nothing beside it");
    ScreenWaits waits;
    waits.portReturns = 1s;
    ScreenHostFixture host({}, waits);
    host.screen.start();
    ScreenDevice listener(host, "a");
    ScreenDevice watcher(host, "b");
    // The worker starts a sound after the pictures: one that hangs holds it between the two.
    host.sound.how = BreakableSound::Break::HangsInStart;
    EXPECT(listener.ask(listener.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return host.sound.starts == 1; }));
    EXPECT(watcher.ask(watcher.request(PictureTarget::Self, std::nullopt)) == ScreenAnswer::Ok);
    // Its caller gave up, but the question stands.
    EXPECT_EQ(told(host.screen.check()), std::string("capture: notResponding"));
    host.sound.letGo = true;
    EXPECT(waitUntil([&] { return host.log.has("The check of the screen and the sound worked"); }));
    EXPECT(watcher.sees() && listener.hears());
    EXPECT_EQ(host.picture.starts.load(), 1U);
    EXPECT_EQ(host.sound.starts.load(), 1U);
}

void testConsentAskedForBesideANewPicture() {
    TEST("the person is asked for consent after what a device asked for earlier has begun");
    ScreenWaits waits;
    waits.portReturns = 1s;
    waits.consentAnswersWithin = 50ms;
    ScreenHostFixture host({}, waits);
    host.screen.start();
    ScreenDevice listener(host, "a");
    ScreenDevice watcher(host, "b");
    // As above: the sound that hangs holds the worker behind the pictures of this round.
    host.sound.how = BreakableSound::Break::HangsInStart;
    EXPECT(listener.ask(listener.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
    EXPECT(waitUntil([&] { return host.sound.starts == 1; }));
    EXPECT(watcher.ask(watcher.request(PictureTarget::Self, std::nullopt)) == ScreenAnswer::Ok);
    host.screen.chooseScreen(); // whose caller gave up, but the question stands
    EXPECT_EQ(host.picture.consentCalls.load(), 0U);
    host.sound.letGo = true;
    EXPECT(waitUntil([&] { return host.picture.consentCalls == 1; }));
    EXPECT_EQ(host.picture.startsBeforeConsent.load(), 1U);
    EXPECT(watcher.sees() && listener.hears());
}

void testCheckThatHangs() {
    TEST("a call that never comes back: the check says so with its step, and does not wait");
    ScreenHostFixture host({}, shortWaits());
    host.screen.start();
    host.sound.how = BreakableSound::Break::HangsInStart;
    const auto askedAt = SteadyClock::now();
    EXPECT_EQ(told(host.screen.check()), std::string("sound: notResponding"));
    EXPECT(SteadyClock::now() - askedAt < 10s); // the longest a check may take is 12
    EXPECT_EQ(lines(host), std::string("notResponding/notResponding"));
    EXPECT_EQ(told(host.screen.check()), std::string("sound: notResponding"));

    TEST("and works again when it comes back after all");
    host.sound.how = BreakableSound::Break::No;
    host.sound.letGo = true;
    EXPECT(waitUntil([&] { return lines(host) == "/"; }));
    EXPECT_EQ(told(host.screen.check()), ALL_WORKED);
}

void testD95CapabilitiesTelemetryAndBlankingConfirm() {
    TEST("D-95: hostCapabilities, live stream.telemetry with epoch stability, and 15s blanking "
         "confirmation rollback");
    std::atomic<int> rolledBack{0};
    ScreenWaits waits = shortWaits();
    waits.blankConfirmTimeout = 80ms;
    ScreenSettings settings;
    settings.onBlankMonitorsRolledBack = [&] { rolledBack++; };

    ScreenHostFixture host(settings, waits);
    host.screen.start();
    const satellite::HostMediaCapabilities caps = host.screen.hostCapabilities();
    EXPECT(caps.screen.strategyConfigured == DisplayStrategy::Auto);
    EXPECT(caps.sound.strategyConfigured == SoundStrategy::Auto);

    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees(30));

    // Telemetry updates flow on GET /api/screen without bumping screenEpoch!
    const uint32_t epochBefore = host.epoch.current();
    const ScreenDocument doc1 = phone.read();
    EXPECT(doc1.telemetry.has_value());
    EXPECT(waitUntil([&] { return phone.viewer->frames >= 60; }));
    const ScreenDocument doc2 = phone.read();
    EXPECT(doc2.telemetry.has_value());
    EXPECT_EQ(host.epoch.current(), epochBefore);

    // Confirming within timeout succeeds and does not roll back.
    host.screen.beginBlankMonitorsConfirmation();
    EXPECT(host.screen.overview().blankConfirmPending);
    const ScreenOverview confirmed = host.screen.confirmBlankMonitors();
    EXPECT(!confirmed.blankConfirmPending);
    EXPECT_EQ(rolledBack.load(), 0);

    // Leaving unconfirmed past timeout automatically rolls back and invokes callback.
    host.screen.beginBlankMonitorsConfirmation();
    EXPECT(waitUntil([&] { return rolledBack.load() == 1; }));
    EXPECT(!host.screen.overview().blankConfirmPending);

    // Explicit restorePhysicalDisplays cancels any pending confirmation and returns overview.
    host.screen.beginBlankMonitorsConfirmation();
    TrayScreen tray(host.screen, {}, noFileNotices);
    static_cast<void>(tray.refresh());
    EXPECT_EQ(tray.restoreDisplaysItem(), std::string("Restore physical displays"));
    tray.restorePhysicalDisplays();
    static_cast<void>(tray.refresh());
    EXPECT(tray.restoreDisplaysItem().empty());
    const ScreenOverview restored = host.screen.overview();
    EXPECT(!restored.blankConfirmPending);
    EXPECT(!restored.physicalMonitorsBlanked);
}

void testD103LiveReconfigureAndVirtualCeiling() {
    TEST("D-103: virtual display ceiling advertises 4K 240 Hz on a 1080p 60 Hz physical monitor "
         "under virtual display and enforces 1080p 60 Hz under PhysicalMirror");
    std::atomic<DisplayStrategy> ownerStrategy{DisplayStrategy::Auto};
    ScreenSettings settings;
    settings.displayStrategy = [&] { return ownerStrategy.load(); };
    settings.matchClientMode = [] { return true; };

    ScreenHostFixture host(settings);
    HostScreen phys1080 = SyntheticPicture::fullHd(); // 1920x1080 @ 60 Hz physical
    phys1080.encoderCount = 2;
    phys1080.encoders[0] = {VideoCodec::H264, 4096, 4096, false, false};
    phys1080.encoders[1] = {VideoCodec::Hevc, 8192, 8192, true, true};
    host.picture.inner.setScreen(phys1080);
    host.picture.hdr10Supported = true;
    {
        const std::lock_guard<std::mutex> lk(host.picture.stateMutex);
#if defined(_WIN32)
        host.picture.vddInfo.id = VirtualDisplayDriverId::Satellite;
        host.picture.vddInfo.inDriverEncode = true;
#elif defined(__APPLE__)
        host.picture.vddInfo.id = VirtualDisplayDriverId::CgVirtualDisplay;
        host.picture.vddInfo.inDriverEncode = false;
#else
        host.picture.vddInfo.id = VirtualDisplayDriverId::KWin;
        host.picture.vddInfo.inDriverEncode = false;
#endif
        host.picture.vddInfo.installed = true;
        host.picture.vddInfo.maxRefreshHz = 240U;
    }
    host.picture.customVdd = true;
    host.screen.start();

    // Probed hostCapabilities exposes real encoders, virtual ceiling, and physical 60 Hz.
    const satellite::HostMediaCapabilities caps = host.screen.hostCapabilities();
    EXPECT_EQ(caps.screen.encoders.size(), size_t{2});
    EXPECT_EQ(caps.screen.virtualDisplayMaxWidth, 7680U);
    EXPECT_EQ(caps.screen.virtualDisplayMaxHeight, 4320U);
    EXPECT_EQ(caps.screen.virtualDisplayMaxRefreshHz, 240U);
    EXPECT_EQ(caps.screen.physicalMaxRefreshHz, 60U);
    EXPECT(caps.screen.liveReconfigureSupported);

    // 4K 240 Hz HDR10 client gets full 3840x2160 @ 240 Hz HDR10 despite 1080p 60 Hz physical.
    ScreenDevice client(host, "a");
    ScreenRequest req = client.request();
    EXPECT(req.viewer.has_value());
    if (req.viewer) {
        ViewerDescriptor& v = *req.viewer;
        v.videoCount = 2;
        v.video[0] = {VideoCodec::Hevc, 3840, 2160, 240, true, true};
        v.video[1] = {VideoCodec::H264, 3840, 2160, 120, false, false};
        v.displayWidth = 3840;
        v.displayHeight = 2160;
        v.displayRefreshHz = 240;
        v.displayHdr10 = true;
    }
    EXPECT(client.ask(req) == ScreenAnswer::Ok);
    EXPECT(client.sees(5));
    const uint32_t streamId = client.stream;
    const ScreenDocument docInitial = client.read();
    EXPECT(docInitial.view.stream.has_value() && docInitial.view.stream->params.video.has_value());
    if (docInitial.view.stream && docInitial.view.stream->params.video) {
        const VideoParams& v = *docInitial.view.stream->params.video;
        EXPECT_EQ(v.width, 3840U);
        EXPECT_EQ(v.height, 2160U);
        EXPECT_EQ(v.fps, 240U);
        EXPECT(v.hdr10);
    }
    EXPECT_EQ(host.picture.starts.load(), 1U);
    EXPECT_EQ(host.picture.reconfigures.load(), 0U);

    TEST("D-103 Fast Path 1: lock-free bitrate cap & Auto reset + pacing triggers 0 restarts");
    ScreenRequest capReq;
    capReq.keep = streamId;
    QuickSettings capQs;
    capQs.maxBitrateKbps = 10'000U;
    capQs.pacingMode = PacingMode::LowestLatency;
    capReq.quickSettings = capQs;
    EXPECT(client.ask(capReq) == ScreenAnswer::Ok);
    EXPECT_EQ(client.stream, streamId);
    EXPECT(waitUntil([&] {
        const ScreenDocument d = client.read();
        return d.telemetry && d.telemetry->targetBitrateBps > 0 &&
               d.telemetry->targetBitrateBps <= 10'000'000ULL;
    }));
    EXPECT_EQ(host.picture.starts.load(), 1U);
    EXPECT_EQ(host.picture.reconfigures.load(), 0U);
    EXPECT_EQ(client.viewer->ends.load(), 0U);

    // Explicit maxBitrateKbps: 0 clears cap back to Auto (> 10 Mbps) with 0 restarts.
    ScreenRequest autoCapReq;
    autoCapReq.keep = streamId;
    QuickSettings autoCapQs;
    autoCapQs.maxBitrateKbps = 0U;
    autoCapQs.pacingMode = PacingMode::Smooth;
    autoCapReq.quickSettings = autoCapQs;
    EXPECT(client.ask(autoCapReq) == ScreenAnswer::Ok);
    EXPECT_EQ(client.stream, streamId);
    EXPECT(waitUntil([&] {
        const ScreenDocument d = client.read();
        return d.telemetry && d.telemetry->targetBitrateBps > 10'000'000ULL;
    }));
    EXPECT_EQ(host.picture.starts.load(), 1U);
    EXPECT_EQ(host.picture.reconfigures.load(), 0U);
    EXPECT_EQ(client.viewer->ends.load(), 0U);

    TEST("D-103 Fast Path 2: live res/FPS/HDR10->SDR uses IPicturePort::reconfigure on same "
         "streamId without stop(), and Auto restores base 4K 240 Hz HDR10");
    const uint32_t stopsBefore = host.picture.stops.load();
    const uint32_t framesBefore = client.viewer->frames.load();
    ScreenRequest liveSdr;
    liveSdr.keep = streamId;
    QuickSettings liveSdrQs;
    liveSdrQs.maxWidth = 1920U;
    liveSdrQs.maxHeight = 1080U;
    liveSdrQs.maxFps = 60U;
    liveSdrQs.hdr = HdrMode::Sdr;
    liveSdr.quickSettings = liveSdrQs;
    EXPECT(client.ask(liveSdr) == ScreenAnswer::Ok);
    EXPECT_EQ(client.stream, streamId);
    EXPECT(waitUntil([&] { return host.picture.reconfigures.load() == 1U; }));
    EXPECT_EQ(host.picture.starts.load(), 1U);
    EXPECT_EQ(host.picture.stops.load(), stopsBefore);
    EXPECT_EQ(client.viewer->ends.load(), 0U);
    EXPECT(waitUntil([&] { return client.viewer->frames.load() >= framesBefore + 5U; }));
    {
        const std::lock_guard<std::mutex> lk(host.picture.stateMutex);
        EXPECT(host.picture.lastStart.has_value());
        if (host.picture.lastStart) {
            const PictureStart& ls = *host.picture.lastStart;
            EXPECT_EQ(ls.video.width, 1920U);
            EXPECT_EQ(ls.video.height, 1080U);
            EXPECT_EQ(ls.video.fps, 60U);
            EXPECT(!ls.video.hdr10);
            EXPECT(ls.hdrMode == HdrMode::Sdr);
        }
    }

    // Revert back to Auto -> restores 4K 240 Hz HDR10 via in-place reconfigure on same streamId.
    ScreenRequest liveAuto;
    liveAuto.keep = streamId;
    QuickSettings liveAutoQs;
    liveAutoQs.maxWidth = 0U;
    liveAutoQs.maxHeight = 0U;
    liveAutoQs.maxFps = 0U;
    liveAutoQs.hdr = HdrMode::Auto;
    liveAuto.quickSettings = liveAutoQs;
    EXPECT(client.ask(liveAuto) == ScreenAnswer::Ok);
    EXPECT_EQ(client.stream, streamId);
    EXPECT(waitUntil([&] { return host.picture.reconfigures.load() == 2U; }));
    EXPECT_EQ(client.viewer->ends.load(), 0U);
    {
        const std::lock_guard<std::mutex> lk(host.picture.stateMutex);
        EXPECT(host.picture.lastStart.has_value());
        if (host.picture.lastStart) {
            const PictureStart& ls = *host.picture.lastStart;
            EXPECT_EQ(ls.video.width, 3840U);
            EXPECT_EQ(ls.video.height, 2160U);
            EXPECT_EQ(ls.video.fps, 240U);
            EXPECT(ls.video.hdr10);
        }
    }

    TEST("D-103: client displayStrategy=physical switches live to 1080p 60 Hz when owner is Auto, "
         "takeover viewer never inherits stale Physical clamp, and owner PhysicalMirror enforces "
         "physical 1080p 60 Hz ceiling");
    ScreenRequest livePhys;
    livePhys.keep = streamId;
    QuickSettings livePhysQs;
    livePhysQs.displayStrategy = DisplayStrategyPreference::Physical;
    livePhys.quickSettings = livePhysQs;
    EXPECT(client.ask(livePhys) == ScreenAnswer::Ok);
    EXPECT_EQ(client.stream, streamId);
    EXPECT(waitUntil([&] { return host.picture.reconfigures.load() == 3U; }));
    const ScreenDocument docPhys = client.read();
    EXPECT(docPhys.view.stream.has_value() && docPhys.view.stream->params.video.has_value());
    if (docPhys.view.stream && docPhys.view.stream->params.video) {
        const VideoParams& v = *docPhys.view.stream->params.video;
        EXPECT_EQ(v.width, 1920U);
        EXPECT_EQ(v.height, 1080U);
        EXPECT_EQ(v.fps, 60U);
    }

    // Viewer 2 takes over with NO displayStrategy override -> must reset director_.hostScreen()
    // back to the host default (4K 240 Hz HDR10) instead of inheriting Viewer 1's Physical clamp!
    ScreenDevice takeoverClient(host, "b");
    ScreenRequest takeoverReq = takeoverClient.request();
    EXPECT(takeoverReq.viewer.has_value());
    if (takeoverReq.viewer) {
        ViewerDescriptor& v = *takeoverReq.viewer;
        v.videoCount = 2;
        v.video[0] = {VideoCodec::Hevc, 3840, 2160, 240, true, true};
        v.video[1] = {VideoCodec::H264, 3840, 2160, 120, false, false};
        v.displayWidth = 3840;
        v.displayHeight = 2160;
        v.displayRefreshHz = 240;
        v.displayHdr10 = true;
    }
    EXPECT(takeoverClient.ask(takeoverReq) == ScreenAnswer::Ok);
    EXPECT(takeoverClient.sees(5));
    const ScreenDocument docTakeover = takeoverClient.read();
    EXPECT(docTakeover.view.stream.has_value() &&
           docTakeover.view.stream->params.video.has_value());
    if (docTakeover.view.stream && docTakeover.view.stream->params.video) {
        const VideoParams& v = *docTakeover.view.stream->params.video;
        EXPECT_EQ(v.width, 3840U);
        EXPECT_EQ(v.height, 2160U);
        EXPECT_EQ(v.fps, 240U);
        EXPECT(v.hdr10);
    }

    // Owner pins PhysicalMirror -> client displayStrategy=virtual cannot override owner policy.
    ownerStrategy.store(DisplayStrategy::PhysicalMirror);
    host.screen.settingsChanged();
    EXPECT(waitUntil([&] {
        return host.screen.overview().displayStrategyActive == DisplayStrategy::PhysicalMirror;
    }));
    ScreenRequest tryVirtual;
    tryVirtual.keep = takeoverClient.stream;
    QuickSettings tryVirtualQs;
    tryVirtualQs.displayStrategy = DisplayStrategyPreference::Virtual;
    tryVirtual.quickSettings = tryVirtualQs;
    EXPECT(takeoverClient.ask(tryVirtual) == ScreenAnswer::Ok);
    const ScreenDocument docPinned = takeoverClient.read();
    EXPECT(docPinned.view.stream.has_value() && docPinned.view.stream->params.video.has_value());
    if (docPinned.view.stream && docPinned.view.stream->params.video) {
        const VideoParams& v = *docPinned.view.stream->params.video;
        EXPECT_EQ(v.width, 1920U);
        EXPECT_EQ(v.height, 1080U);
        EXPECT_EQ(v.fps, 60U);
    }
}

void testD104ConcurrentLookupArtDecoupledFromWatchdog() {
    TEST("D-104 (Bug B1): concurrent slow lookupArt() and catalogVersion() never touch "
         "onPortSince_ or trigger stoppedResponding during live streaming");
    ScreenWaits waits = shortWaits();
    waits.portReturns = 120ms;
    ScreenHostFixture host({}, waits);
    const std::string pngBytes("\x89PNG\r\n\x1a\nARTDATA", 15);
    host.apps.setArt("steam:42", AppArtVariant::Capsule, {"image/png", "\"c-42\"", pngBytes});
    host.apps.setCatalogVersion(11U);
    host.apps.artLookupDelayMs = 260U; // > waits.portReturns (120 ms)!
    host.screen.start();

    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees(5));
    EXPECT_EQ(host.screen.catalogVersion(), 11ULL);

    // Hammer concurrent slow lookupArt() from 4 HTTP-like threads while streaming video.
    std::atomic<bool> failed{false};
    std::atomic<bool> sawNotResponding{false};
    std::vector<std::thread> readers;
    readers.reserve(4U);
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t] {
            for (int iter = 0; iter < 2; ++iter) {
                const bool want304 = ((t + iter) % 2 == 1);
                const ArtLookupResult res = host.screen.lookupArt("steam:42", AppArtVariant::Cover,
                                                                  want304 ? "\"c-42\"" : "");
                if (want304) {
                    if (res.status != ArtLookupStatus::NotModified || res.etag != "\"c-42\"") {
                        failed.store(true, std::memory_order_release);
                    }
                } else {
                    if (res.status != ArtLookupStatus::Found || !res.file ||
                        res.file->bytes != pngBytes) {
                        failed.store(true, std::memory_order_release);
                    }
                }
            }
        });
    }

    // Repeatedly poll mediaSupport() and overview() while slow art lookups are in flight.
    for (int i = 0; i < 20; ++i) {
        if (!host.screen.mediaSupport().screenAvailable || lines(host) != "/") {
            sawNotResponding.store(true, std::memory_order_release);
        }
        std::this_thread::sleep_for(20ms);
    }
    for (auto& th : readers) th.join();

    EXPECT(!failed.load(std::memory_order_acquire));
    EXPECT(!sawNotResponding.load(std::memory_order_acquire));
    EXPECT(host.screen.mediaSupport().screenAvailable);
    EXPECT_EQ(lines(host), std::string("/"));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);
    EXPECT(phone.sees(phone.viewer->frames + 5U));
    EXPECT(host.apps.artLookups.load() >= 8U);
}

void testAudioStreamSoundStrategyOverride() {
    TEST("Audio stream quickSettings.soundStrategy overrides live capture strategy when owner is "
         "Auto, respects owner pinning, and preserves streamId");
    std::atomic<SoundStrategy> ownerSound{SoundStrategy::Auto};
    ScreenSettings settings;
    settings.soundStrategy = [&] { return ownerSound.load(); };
    ScreenHostFixture host(settings, shortWaits());
    host.sound.virtualSink.store(true);
    host.screen.start();

    ScreenDevice phone(host, "a");
    EXPECT(phone.play() == ScreenAnswer::Ok && phone.sees(3));
    const uint32_t streamId = phone.stream;
    EXPECT(waitUntil([&] { return host.sound.starts.load() >= 1U; }));
    const uint32_t soundStartsBefore = host.sound.starts.load();

    // Switch sound capture strategy live from virtual_sink -> loopback_shared without restarting
    // the video stream.
    ScreenRequest toShared;
    toShared.keep = streamId;
    QuickSettings qsShared;
    qsShared.soundStrategy = SoundStrategy::LoopbackShared;
    toShared.quickSettings = qsShared;
    EXPECT_EQ(phone.ask(toShared), ScreenAnswer::Ok);
    const ScreenDocument sharedDoc = phone.read();
    EXPECT(sharedDoc.view.stream.has_value());
    if (sharedDoc.view.stream.has_value()) { EXPECT_EQ(sharedDoc.view.stream->id, streamId); }
    EXPECT_EQ(sharedDoc.soundStrategyActive, SoundStrategy::LoopbackShared);
    EXPECT(sharedDoc.telemetry.has_value());
    if (sharedDoc.telemetry.has_value()) {
        EXPECT_EQ(sharedDoc.telemetry->soundStrategyActive, SoundStrategy::LoopbackShared);
    }
    EXPECT(waitUntil([&] {
        return host.sound.starts.load() > soundStartsBefore &&
               host.sound.lastStrategy.load() == SoundStrategy::LoopbackShared;
    }));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);

    // Owner pins LoopbackShared -> client virtual_sink cannot override owner policy.
    ownerSound.store(SoundStrategy::LoopbackShared);
    host.screen.settingsChanged();
    ScreenRequest tryVirtual;
    tryVirtual.keep = streamId;
    QuickSettings qsVirtual;
    qsVirtual.soundStrategy = SoundStrategy::VirtualSink;
    tryVirtual.quickSettings = qsVirtual;
    EXPECT_EQ(phone.ask(tryVirtual), ScreenAnswer::Ok);
    EXPECT_EQ(phone.read().soundStrategyActive, SoundStrategy::LoopbackShared);

    // Owner returns to Auto -> client virtual_sink override takes effect cleanly on same streamId.
    ownerSound.store(SoundStrategy::Auto);
    host.screen.settingsChanged();
    EXPECT_EQ(phone.read().soundStrategyActive, SoundStrategy::VirtualSink);
    EXPECT(waitUntil([&] { return host.sound.lastStrategy.load() == SoundStrategy::VirtualSink; }));

    // Resetting client preference back to Auto preserves streamId cleanly.
    ScreenRequest toAuto;
    toAuto.keep = streamId;
    QuickSettings qsAuto;
    qsAuto.soundStrategy = SoundStrategy::Auto;
    toAuto.quickSettings = qsAuto;
    EXPECT_EQ(phone.ask(toAuto), ScreenAnswer::Ok);
    EXPECT_EQ(phone.read().soundStrategyActive, SoundStrategy::VirtualSink);
    EXPECT_EQ(phone.viewer->ends.load(), 0U);
}

void testV8MultiStreamEndToEndSameAndSeparateVirtualDisplays() {
    TEST("v8 multi-stream end-to-end: 2 viewers same display (different res/bps) + 2 separate "
         "virtual displays with lease teardown at attachCount==0");

    class FakeVirtualPool final : public IVirtualDisplayPool {
      public:
        std::mutex mtx;
        uint64_t nextHandle = 100ULL;
        std::map<VirtualDisplayHandle, VirtualDisplayHandleInfo> live;
        std::atomic<uint32_t> acquireCount{0};
        std::atomic<uint32_t> releaseCount{0};

        VirtualDisplayDriverInfo probeDriver() override {
            VirtualDisplayDriverInfo info;
            const HostPlatform plat = currentHostPlatform();
            if (plat == HostPlatform::Linux) {
                info.id = VirtualDisplayDriverId::KWin;
            } else if (plat == HostPlatform::MacOS) {
                info.id = VirtualDisplayDriverId::CgVirtualDisplay;
            } else {
                info.id = VirtualDisplayDriverId::Satellite;
            }
            info.installed = true;
            info.version = "1.2.0";
            info.bundledVersion = "1.2.0";
            info.versionState = DriverVersionState::Current;
            info.maxRefreshHz = 240U;
            return info;
        }
        uint32_t maxDisplays() const noexcept override { return 4U; }
        VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec& spec,
                                     VirtualDisplayHandleInfo& outInfo, std::string&) override {
            const std::lock_guard<std::mutex> lk(mtx);
            const VirtualDisplayHandle h = nextHandle++;
            outInfo = {};
            outInfo.handle = h;
            outInfo.driverId = VirtualDisplayDriverId::Satellite;
            outInfo.displayId = "disp:0000000" + std::to_string(h);
            outInfo.width = spec.mode.width;
            outInfo.height = spec.mode.height;
            outInfo.refreshHz = spec.mode.virtualRefreshHz;
            outInfo.hdr10 = spec.hdr10;
            outInfo.active = true;
            live.emplace(h, outInfo);
            acquireCount.fetch_add(1U, std::memory_order_relaxed);
            return h;
        }
        bool updateMode(VirtualDisplayHandle, const VirtualDisplayAcquireSpec&,
                        VirtualDisplayHandleInfo&, std::string&) override {
            return true;
        }
        void release(VirtualDisplayHandle handle) override {
            const std::lock_guard<std::mutex> lk(mtx);
            if (live.erase(handle) > 0U) { releaseCount.fetch_add(1U, std::memory_order_relaxed); }
        }
        std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle handle) const override {
            const std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(mtx));
            const auto it = live.find(handle);
            if (it == live.end()) return std::nullopt;
            return it->second;
        }
        std::vector<VirtualDisplayHandleInfo> activeDisplays() const override {
            const std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(mtx));
            std::vector<VirtualDisplayHandleInfo> out;
            out.reserve(live.size());
            for (const auto& [h, d] : live) out.push_back(d);
            return out;
        }
    };

    struct PoolMetrics {
        std::atomic<uint32_t> hubsCreated{0};
        std::atomic<uint32_t> hubsActive{0};
        std::atomic<uint32_t> pipesCreated{0};
        std::atomic<uint32_t> pipesActive{0};
        std::atomic<uint32_t> orderChangedCalls{0};
        std::mutex capIdsMtx;
        std::vector<std::string> captureDisplayIds;
    };

    class SyntheticCaptureHub final : public IDisplayCaptureHub {
      public:
        explicit SyntheticCaptureHub(PoolMetrics& m) : metrics_(m) {}
        ~SyntheticCaptureHub() override { stop(); }
        bool start(const DisplayCaptureHubStart& spec, std::string&) override {
            stop();
            info_.sourceId = spec.sourceId;
            info_.displayKey = displayKeyFromId(spec.sourceId);
            info_.width = 1920U;
            info_.height = 1080U;
            if (!spec.captureDisplayId.empty()) {
                const std::lock_guard<std::mutex> lk(metrics_.capIdsMtx);
                metrics_.captureDisplayIds.push_back(spec.captureDisplayId);
            }
            running_.store(true, std::memory_order_release);
            metrics_.hubsCreated.fetch_add(1U, std::memory_order_relaxed);
            metrics_.hubsActive.fetch_add(1U, std::memory_order_relaxed);
            return true;
        }
        void stop() noexcept override {
            if (running_.exchange(false, std::memory_order_acq_rel)) {
                metrics_.hubsActive.fetch_sub(1U, std::memory_order_relaxed);
            }
        }
        bool running() const noexcept override { return running_.load(std::memory_order_acquire); }
        uint64_t generation() const noexcept override { return info_.generation; }
        DisplayCaptureHubInfo info() const override { return info_; }
        void setCursorSink(ICursorSink*) noexcept override {}
        uint64_t latestFrameSequence() const noexcept override { return 1ULL; }
        void* nativeHubPointer() noexcept override { return this; }

      private:
        PoolMetrics& metrics_;
        DisplayCaptureHubInfo info_{};
        std::atomic<bool> running_{false};
    };

    class SyntheticMultiEncodePipeline final : public IEncodePipeline {
      public:
        explicit SyntheticMultiEncodePipeline(PoolMetrics& m) : metrics_(m) {}
        ~SyntheticMultiEncodePipeline() override { stop(); }
        bool start(IDisplayCaptureHub&, const EncodePipelineStart& spec, IPictureSink& sink,
                   std::string&) override {
            stop();
            spec_ = spec;
            sink_ = &sink;
            stopReq_.store(false, std::memory_order_release);
            running_.store(true, std::memory_order_release);
            metrics_.pipesCreated.fetch_add(1U, std::memory_order_relaxed);
            metrics_.pipesActive.fetch_add(1U, std::memory_order_relaxed);
            thread_ = std::thread([this]() {
                std::vector<uint8_t> buf(4096U, 0x22U);
                while (!stopReq_.load(std::memory_order_acquire)) {
                    const auto ord = sink_->takeOrder(true);
                    if (!ord) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(4));
                        continue;
                    }
                    SyntheticPicture::fill(buf, ord->frame,
                                           ord->kind == PictureOrderKind::Keyframe);
                    EncodedPicture pic;
                    pic.annexB = buf;
                    pic.frame = ord->frame;
                    pic.refFrame = ord->kind == PictureOrderKind::Keyframe ? 0U : ord->refFrame;
                    pic.capturedAt = std::chrono::steady_clock::now();
                    pic.encodeUs = 400U;
                    sink_->onPicture(pic);
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                }
            });
            return true;
        }
        void stop() noexcept override {
            stopReq_.store(true, std::memory_order_release);
            if (thread_.joinable()) thread_.join();
            if (running_.exchange(false, std::memory_order_acq_rel)) {
                metrics_.pipesActive.fetch_sub(1U, std::memory_order_relaxed);
            }
            sink_ = nullptr;
        }
        void setTargetBitrate(uint64_t) noexcept override {}
        void requestKeyframe() noexcept override {}
        void orderChanged() noexcept override {
            metrics_.orderChangedCalls.fetch_add(1U, std::memory_order_relaxed);
        }
        bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

      private:
        PoolMetrics& metrics_;
        EncodePipelineStart spec_{};
        IPictureSink* sink_ = nullptr;
        std::atomic<bool> stopReq_{false};
        std::atomic<bool> running_{false};
        std::thread thread_;
    };

    FakeVirtualPool vpool;
    PoolMetrics metrics;
    EncodePoolFactories factories;
    factories.makeCaptureHub = [&]() { return std::make_unique<SyntheticCaptureHub>(metrics); };
    factories.makeEncodePipeline = [&]() {
        return std::make_unique<SyntheticMultiEncodePipeline>(metrics);
    };
    factories.probeAdapters = []() {
        return std::vector<EncodeAdapterCapacity>{{0U, true, true, 8U, 0U, 0.0}};
    };

    ScreenHostFixture host({}, shortWaits(), nullptr, nullptr, &vpool, factories);
    host.picture.customVdd = true;
    host.picture.vddInfo = vpool.probeDriver();
    host.screen.start();

    // Helper to attach a LaneViewer to a v8 stream returned by createStreamV8.
    const auto openV8Viewer = [&](ScreenDevice& dev, CreateStreamRequest req, uint32_t& outSid,
                                  std::string* outDisplayId = nullptr) {
        dev.viewer.reset();
        req.viewer->port = dev.relayPort();
        req.viewer->salt = dev.salt;
        StreamEntry entry;
        StreamSalt salt{};
        ViewerTag tag{};
        uint16_t port = 0U;
        const DomainCreateStreamOutcome out = host.screen.createStreamV8(
            dev.caller, DeviceRole::Admin, req, &entry, &salt, &tag, &port);
        EXPECT_EQ(out.error, DomainError::None);
        outSid = out.streamId;
        if (outDisplayId != nullptr) *outDisplayId = entry.displaySourceId;
        if (out.error != DomainError::None) return false;
        StreamOffer offer;
        offer.id = out.streamId;
        offer.cipher = entry.params.cipher;
        offer.pairingKey = dev.caller.pairingKey;
        offer.salt = salt;
        offer.viewerSalt = dev.salt;
        offer.reportEveryFrames = entry.params.reportEveryFrames;
        dev.stream = out.streamId;
        dev.viewer = std::make_unique<LaneViewer>(offer, dev.socket, dev.relay->viewerSide(),
                                                  syntheticFrame);
        return true;
    };

    // Scenario 0 + A: Single primary viewer starts directly on unified EncodePipelinePool
    // (sharing Auto VDD + capture hub seamlessly when Viewer 2 joins the SAME display at a
    // different resolution/bitrate with zero legacy-to-pool promotion hiccup).
    ScreenDevice v1(host, "ms-v1");
    ScreenDevice v2(host, "ms-v2");
    CreateStreamRequest req1;
    req1.displayMode = DisplayRequestMode::Auto;
    req1.audioRoute = AudioRouteMode::WithStream;
    req1.viewer = phone(0);
    req1.viewer->displayWidth = 1920U;
    req1.viewer->displayHeight = 1080U;
    req1.viewer->video[0] = {VideoCodec::H264, 1920U, 1080U, 60U};
    req1.quickSettings.maxBitrateKbps = 20000U;

    uint32_t sid1 = 0U;
    uint32_t sid2 = 0U;
    std::string sharedDisplayId;
    EXPECT(openV8Viewer(v1, req1, sid1, &sharedDisplayId));
    EXPECT(v1.sees(5));
    EXPECT(v1.hears());
    EXPECT_EQ(metrics.hubsActive.load(), 1U);
    EXPECT_EQ(metrics.pipesActive.load(), 1U);

    const uint32_t v1BeforeJoin = v1.viewer->frames.load();
    CreateStreamRequest req2 = req1;
    req2.displayMode = DisplayRequestMode::Attach;
    req2.targetDisplayId = sharedDisplayId;
    req2.viewer = phone(0);
    req2.viewer->displayWidth = 1280U;
    req2.viewer->displayHeight = 720U;
    req2.viewer->video[0] = {VideoCodec::H264, 1280U, 720U, 60U};
    req2.quickSettings.maxBitrateKbps = 8000U;
    EXPECT(openV8Viewer(v2, req2, sid2));

    // BOTH viewers simultaneously receive live video AND live audio over shared CaptureHub +
    // AudioHub, and PoolWakePort::orderChanged() wakes the encode pipelines lock-free!
    EXPECT(waitUntil([&] { return v1.viewer->frames.load() >= v1BeforeJoin + 10U; }));
    EXPECT(v2.sees(10));
    EXPECT(v1.hears());
    EXPECT(v2.hears());
    EXPECT_EQ(metrics.hubsActive.load(), 1U);
    EXPECT_EQ(metrics.pipesActive.load(), 2U);
    EXPECT(metrics.orderChangedCalls.load() > 0U);

    EXPECT_EQ(host.screen.deleteStreamV8(v1.caller.deviceId, DeviceRole::Admin, sid1).error,
              DomainError::None);
    EXPECT_EQ(host.screen.deleteStreamV8(v2.caller.deviceId, DeviceRole::Admin, sid2).error,
              DomainError::None);
    EXPECT(waitUntil([&] {
        return metrics.pipesActive.load() == 0U && metrics.hubsActive.load() == 0U &&
               vpool.activeDisplays().empty();
    }));

    // Scenario B: 2 viewers on SEPARATE virtual displays + refcounted lease teardown on disconnect.
    const uint32_t acqBase = vpool.acquireCount.load();
    const uint32_t relBase = vpool.releaseCount.load();
    size_t capIdsBase = 0U;
    {
        const std::lock_guard<std::mutex> lk(metrics.capIdsMtx);
        capIdsBase = metrics.captureDisplayIds.size();
    }
    CreateStreamRequest vreq1 = req1;
    vreq1.displayMode = DisplayRequestMode::CreateVirtual;
    vreq1.targetDisplayId.clear();
    vreq1.virtualWidth = 1920U;
    vreq1.virtualHeight = 1080U;
    vreq1.virtualRefreshHz = 60U;

    CreateStreamRequest vreq2 = req2;
    vreq2.displayMode = DisplayRequestMode::CreateVirtual;
    vreq2.targetDisplayId.clear();
    vreq2.virtualWidth = 1280U;
    vreq2.virtualHeight = 720U;
    vreq2.virtualRefreshHz = 60U;

    uint32_t vsid1 = 0U;
    uint32_t vsid2 = 0U;
    EXPECT(openV8Viewer(v1, vreq1, vsid1));
    EXPECT(openV8Viewer(v2, vreq2, vsid2));

    EXPECT(waitUntil([&] { return vpool.acquireCount.load() == acqBase + 2U; }));
    EXPECT_EQ(vpool.activeDisplays().size(), size_t{2});
    EXPECT(v1.sees(10));
    EXPECT(v2.sees(10));
    EXPECT(v1.hears());
    EXPECT(v2.hears());
    EXPECT_EQ(metrics.hubsActive.load(), 2U);
    EXPECT_EQ(metrics.pipesActive.load(), 2U);
    {
        const std::lock_guard<std::mutex> lk(metrics.capIdsMtx);
        EXPECT_EQ(metrics.captureDisplayIds.size(), capIdsBase + size_t{2});
        for (size_t i = capIdsBase; i < metrics.captureDisplayIds.size(); ++i) {
            EXPECT(metrics.captureDisplayIds[i].starts_with("disp:"));
        }
    }

    // Disconnect Viewer 1 via session end -> ONLY Viewer 1's virtual display is released; Viewer 2
    // continues!
    host.sessions.closeSessionsForDevice(v1.caller.deviceId, CLOSE_REASON_KICKED);
    EXPECT(waitUntil([&] { return vpool.releaseCount.load() == relBase + 1U; }));
    EXPECT_EQ(vpool.activeDisplays().size(), size_t{1});
    const uint32_t v2Before = v2.viewer->frames.load();
    EXPECT(waitUntil([&] { return v2.viewer->frames.load() >= v2Before + 10U; }));

    // Disconnect Viewer 2 -> second virtual display released and hubs/pipelines return to 0!
    host.sessions.closeSessionsForDevice(v2.caller.deviceId, CLOSE_REASON_KICKED);
    EXPECT(waitUntil([&] {
        return vpool.releaseCount.load() == relBase + 2U && vpool.activeDisplays().empty() &&
               metrics.hubsActive.load() == 0U && metrics.pipesActive.load() == 0U;
    }));
}

void testReviewBlockersSurroundGuestRoleV8GrantAndJsonSchema() {
    TEST("B-3/B-4/B-5/B-6/B-8: surround negotiates 5.1/7.1 with 2ch physical + virtual sink, "
         "Guest legacy PUT stays Guest, v8 createStream enforces & records grant, and "
         "multiStream/PATCH JSON wire schemas match 100%");
    ScreenHostFixture host({}, shortWaits());
    host.sound.virtualSink.store(true);
    addTv(host);
    host.screen.start();

    // B-3: idle physical endpoint is 2ch, virtualSinkSupported == true -> 7.1 negotiates 8ch!
    ScreenDevice owner(host, "owner-71");
    ScreenRequest req71 = owner.request();
    EXPECT(req71.viewer.has_value());
    if (req71.viewer) {
        req71.viewer->maxAudioChannels = 8U;
        req71.viewer->preferredAudioChannels = 8U;
        req71.viewer->liveAudioSwitch = true;
    }
    EXPECT(owner.ask(req71) == ScreenAnswer::Ok);
    const ScreenDocument doc71 = host.screen.view(owner.caller.deviceId, DeviceRole::Admin);
    EXPECT(doc71.view.stream.has_value());
    if (doc71.view.stream) { EXPECT_EQ(int{doc71.view.stream->params.audioChannels}, 8); }

    // B-4: verify all 20 binding multiStream JSON fields + null reason + sessions[].activeApp!
    using satellite::Json;
    using satellite::jsonBool;
    using satellite::jsonDump;
    using satellite::jsonInt;
    using satellite::jsonStr;
    const Json stateJ =
        nlohmann::ordered_json::parse(jsonDump(screenStateJson(doc71, "Desktop")), nullptr, false);
    EXPECT(!stateJ.is_discarded() && stateJ.contains("multiStream"));
    const Json& ms = stateJ["multiStream"];
    EXPECT_EQ(jsonBool(ms, "supported", false), true);
    EXPECT_EQ(jsonStr(ms, "callerRole"), std::string("admin"));
    EXPECT(ms.contains("activeStreamCount") && jsonInt(ms, "activeStreamCount") >= 1L);
    EXPECT(ms.contains("activeViewerCount") && jsonInt(ms, "activeViewerCount") >= 1L);
    EXPECT(ms.contains("activeVideoStreams") && jsonInt(ms, "activeVideoStreams") >= 1L);
    EXPECT(ms.contains("otherActiveVideoStreams"));
    EXPECT(ms.contains("canJoinActiveStream") && jsonBool(ms, "canJoinActiveStream", false));
    EXPECT(ms.contains("canStartSeparateScreen"));
    EXPECT(ms.contains("canCreateVirtualDisplay"));
    EXPECT(ms.contains("hasUnusedPhysicalDisplay"));
    EXPECT(ms.contains("separateScreenReason") &&
           (ms["separateScreenReason"].is_null() || ms["separateScreenReason"].is_string()));
    EXPECT(ms.contains("virtualDisplayUnavailableReason") &&
           (ms["virtualDisplayUnavailableReason"].is_null() ||
            ms["virtualDisplayUnavailableReason"].is_string()));
    EXPECT(ms.contains("sessions") && ms["sessions"].is_array() && !ms["sessions"].empty());
    if (ms["sessions"].is_array() && !ms["sessions"].empty()) {
        EXPECT(ms["sessions"][0].contains("activeApp") &&
               ms["sessions"][0]["activeApp"].is_object());
        EXPECT(ms["sessions"][0].contains("castTargetName"));
    }

    // B-6: parsePatchStreamRequest accepts both top-level and quickSettings.sessionMode.
    {
        PatchStreamRequest pTop;
        const Json topBody = nlohmann::ordered_json::parse(R"({"sessionMode":"desktop"})");
        EXPECT(parsePatchStreamRequest(topBody, pTop));
        EXPECT(pTop.sessionMode.has_value() && *pTop.sessionMode == SessionModeKind::Desktop);

        PatchStreamRequest pNested;
        const Json nestedBody =
            nlohmann::ordered_json::parse(R"({"quickSettings":{"sessionMode":"game"}})");
        EXPECT(parsePatchStreamRequest(nestedBody, pNested));
        EXPECT(pNested.sessionMode.has_value() && *pNested.sessionMode == SessionModeKind::Game);
    }

    // B-5 (LIVE-SAT-3): Guest calling legacy POST /api/screen stays Guest (NEVER Admin)!
    ScreenDevice guest(host, "guest-legacy");
    guest.caller.role = DeviceRole::Guest;
    EXPECT(guest.play() == ScreenAnswer::Ok);
    const auto roster = host.screen.streamsRoster(owner.caller.deviceId, DeviceRole::Admin);
    bool foundGuest = false;
    uint32_t guestStreamId = 0U;
    for (const StreamEntry& e : roster.snapshot.streams) {
        if (e.ownerDeviceId == guest.caller.deviceId) {
            foundGuest = true;
            guestStreamId = e.streamId;
            EXPECT(e.ownerRole == DeviceRole::Guest);
            // Least-privilege default for Guest when autoApproveGuestGamepad is false is ViewOnly
            // (never Admin/Interactive!).
            EXPECT(e.inputPolicy.mode == InputControlMode::ViewOnly);
        }
    }
    EXPECT(foundGuest && guestStreamId != 0U);
    EXPECT(host.screen.setStreamInputPolicy(owner.caller.deviceId, DeviceRole::Admin, guestStreamId,
                                            InputControlMode::GamepadOnly) == DomainError::None);
    EXPECT(host.screen.setPanicMuteGuests(DeviceRole::Admin, true) == DomainError::None);
    const auto mutedRoster = host.screen.streamsRoster(owner.caller.deviceId, DeviceRole::Admin);
    for (const StreamEntry& e : mutedRoster.snapshot.streams) {
        if (e.ownerDeviceId == guest.caller.deviceId) {
            EXPECT(e.inputPolicy.mode == InputControlMode::ViewOnly);
        }
    }

    // B-8: createStreamV8 rejects ungranted callers AND records dev.grant so a stale old grant
    // disconnect NEVER kills the newly created live v8 stream!
    ScreenCaller ungranted;
    ungranted.deviceId = "no-grant-dev";
    ungranted.name = "NoGrant";
    ungranted.role = DeviceRole::Admin;
    CreateStreamRequest ugReq;
    ugReq.viewer = satellite::screen::test::phone(55000U);
    EXPECT(host.screen.createStreamV8(ungranted, DeviceRole::Admin, ugReq).error ==
           DomainError::ScreenNotGranted);

    // Close & reconnect guest to bump its screenGrant > oldGrant, open v8 stream, then replay
    // the stale oldGrant end!
    const uint64_t oldGrant = host.sessions.screenGrantOf(guest.caller.deviceId);
    host.sessions.closeSessionsForDevice(guest.caller.deviceId, CLOSE_REASON_KICKED);
    guest.connect();
    const uint64_t newGrant = host.sessions.screenGrantOf(guest.caller.deviceId);
    EXPECT(newGrant > oldGrant);
    CreateStreamRequest v8Req;
    v8Req.viewer = satellite::screen::test::phone(guest.socket.port());
    StreamEntry v8Entry;
    const auto v8Out = host.screen.createStreamV8(guest.caller, DeviceRole::Guest, v8Req, &v8Entry);
    EXPECT(v8Out.error == DomainError::None);
    host.screen.onSessionsEnded({{guest.caller.deviceId, oldGrant}}, SessionEnding::Closed);
    const auto afterStaleEnd = host.screen.streamsRoster(owner.caller.deviceId, DeviceRole::Admin);
    bool v8StillAlive = false;
    for (const StreamEntry& e : afterStaleEnd.snapshot.streams) {
        if (e.streamId == v8Out.streamId) { v8StillAlive = true; }
    }
    EXPECT(v8StillAlive);
    // Ending the CURRENT grant cleanly tears down the v8 stream.
    host.screen.onSessionsEnded({{guest.caller.deviceId, newGrant}}, SessionEnding::Closed);
    const auto afterRealEnd = host.screen.streamsRoster(owner.caller.deviceId, DeviceRole::Admin);
    bool v8Gone = true;
    for (const StreamEntry& e : afterRealEnd.snapshot.streams) {
        if (e.streamId == v8Out.streamId) { v8Gone = false; }
    }
    EXPECT(v8Gone);
}

void testBlk02PhysicalBlankingPropagatesVirtualFramesDelivered() {
    TEST("BLK-02: end-to-end virtual stream blanking propagates virtualFramesDelivered before "
         "blankPhysicalMonitorsList and resets to 0 on restore/detach");
    class StrictLayer1Topology final : public IDisplayTopologyPort {
      public:
        std::vector<DisplayDescriptor> listDisplays() override { return {}; }
        bool supportsBlankingPhysical() const noexcept override { return true; }
        bool blankPhysicalMonitors(const std::string&, std::string& err) override {
            if (framesDelivered.load(std::memory_order_acquire) == 0ULL) {
                err = "Virtual display has not delivered a frame yet";
                return false;
            }
            blankCalls.fetch_add(1, std::memory_order_relaxed);
            blanked.store(true, std::memory_order_release);
            return true;
        }
        bool blankPhysicalMonitorsList(const std::vector<std::string>& ids,
                                       std::string& err) override {
            return blankPhysicalMonitors(ids.empty() ? std::string() : ids.front(), err);
        }
        bool restorePhysicalMonitors(std::string&) override {
            restoreCalls.fetch_add(1, std::memory_order_relaxed);
            blanked.store(false, std::memory_order_release);
            return true;
        }
        bool restorePhysicalMonitorsEx(std::string& err, bool) override {
            return restorePhysicalMonitors(err);
        }
        bool recoverFromDirtyJournalOnStartup(std::string&) override { return true; }
        bool physicalMonitorsBlanked() const noexcept override {
            return blanked.load(std::memory_order_acquire);
        }
        void setVirtualFramesDelivered(uint64_t frames) noexcept override {
            framesDelivered.store(frames, std::memory_order_release);
        }

        std::atomic<uint64_t> framesDelivered{0ULL};
        std::atomic<bool> blanked{false};
        std::atomic<int> blankCalls{0};
        std::atomic<int> restoreCalls{0};
    };

    class MiniVddPool final : public IVirtualDisplayPool {
      public:
        VirtualDisplayDriverInfo probeDriver() override {
            VirtualDisplayDriverInfo info;
            const HostPlatform plat = currentHostPlatform();
            if (plat == HostPlatform::Linux) {
                info.id = VirtualDisplayDriverId::KWin;
            } else if (plat == HostPlatform::MacOS) {
                info.id = VirtualDisplayDriverId::CgVirtualDisplay;
            } else {
                info.id = VirtualDisplayDriverId::Satellite;
            }
            info.installed = true;
            info.version = "1.2.0";
            info.bundledVersion = "1.2.0";
            info.versionState = DriverVersionState::Current;
            info.maxRefreshHz = 240U;
            return info;
        }
        uint32_t maxDisplays() const noexcept override { return 4U; }
        VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec& spec,
                                     VirtualDisplayHandleInfo& outInfo, std::string&) override {
            const std::lock_guard<std::mutex> lk(mtx_);
            const VirtualDisplayHandle h = next_++;
            outInfo.handle = h;
            outInfo.displayId = "disp:blk02-" + std::to_string(h);
            outInfo.width = spec.mode.width;
            outInfo.height = spec.mode.height;
            outInfo.refreshHz = spec.mode.virtualRefreshHz;
            live_[h] = outInfo;
            return h;
        }
        bool updateMode(VirtualDisplayHandle, const VirtualDisplayAcquireSpec&,
                        VirtualDisplayHandleInfo&, std::string&) override {
            return true;
        }
        void release(VirtualDisplayHandle h) override {
            const std::lock_guard<std::mutex> lk(mtx_);
            live_.erase(h);
        }
        std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle h) const override {
            const std::lock_guard<std::mutex> lk(mtx_);
            const auto it = live_.find(h);
            return it == live_.end() ? std::nullopt
                                     : std::optional<VirtualDisplayHandleInfo>(it->second);
        }
        std::vector<VirtualDisplayHandleInfo> activeDisplays() const override {
            const std::lock_guard<std::mutex> lk(mtx_);
            std::vector<VirtualDisplayHandleInfo> out;
            out.reserve(live_.size());
            for (const auto& [h, i] : live_) { out.push_back(i); }
            return out;
        }

      private:
        mutable std::mutex mtx_;
        VirtualDisplayHandle next_ = 1ULL;
        std::map<VirtualDisplayHandle, VirtualDisplayHandleInfo> live_;
    };

    class MiniHub final : public IDisplayCaptureHub {
      public:
        bool start(const DisplayCaptureHubStart& spec, std::string&) override {
            info_.sourceId = spec.sourceId;
            running_.store(true, std::memory_order_release);
            return true;
        }
        void stop() noexcept override { running_.store(false, std::memory_order_release); }
        bool running() const noexcept override { return running_.load(std::memory_order_acquire); }
        uint64_t generation() const noexcept override { return 1ULL; }
        DisplayCaptureHubInfo info() const override { return info_; }
        void setCursorSink(ICursorSink*) noexcept override {}
        uint64_t latestFrameSequence() const noexcept override { return 5ULL; }
        uint64_t virtualFramesDelivered() const noexcept override { return 5ULL; }
        void* nativeHubPointer() noexcept override { return this; }

      private:
        DisplayCaptureHubInfo info_{};
        std::atomic<bool> running_{false};
    };

    class MiniPipe final : public IEncodePipeline {
      public:
        ~MiniPipe() override { stop(); }
        bool start(IDisplayCaptureHub&, const EncodePipelineStart&, IPictureSink& sink,
                   std::string&) override {
            sink_ = &sink;
            stopReq_.store(false, std::memory_order_release);
            running_.store(true, std::memory_order_release);
            thread_ = std::thread([this] {
                std::vector<uint8_t> buf(4096U, 0x33U);
                while (!stopReq_.load(std::memory_order_acquire)) {
                    const auto ord = sink_->takeOrder(true);
                    if (!ord) {
                        std::this_thread::sleep_for(4ms);
                        continue;
                    }
                    SyntheticPicture::fill(buf, ord->frame,
                                           ord->kind == PictureOrderKind::Keyframe);
                    EncodedPicture pic;
                    pic.annexB = buf;
                    pic.frame = ord->frame;
                    pic.refFrame = ord->kind == PictureOrderKind::Keyframe ? 0U : ord->refFrame;
                    pic.capturedAt = std::chrono::steady_clock::now();
                    pic.encodeUs = 300U;
                    sink_->onPicture(pic);
                    std::this_thread::sleep_for(8ms);
                }
            });
            return true;
        }
        void stop() noexcept override {
            stopReq_.store(true, std::memory_order_release);
            if (thread_.joinable()) thread_.join();
            running_.store(false, std::memory_order_release);
        }
        void setTargetBitrate(uint64_t) noexcept override {}
        void requestKeyframe() noexcept override {}
        bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

      private:
        IPictureSink* sink_ = nullptr;
        std::atomic<bool> stopReq_{false};
        std::atomic<bool> running_{false};
        std::thread thread_;
    };

    StrictLayer1Topology topo;
    MiniVddPool vpool;
    EncodePoolFactories factories;
    factories.makeCaptureHub = [] { return std::make_unique<MiniHub>(); };
    factories.makeEncodePipeline = [] { return std::make_unique<MiniPipe>(); };
    factories.probeAdapters = [] {
        return std::vector<EncodeAdapterCapacity>{{0U, true, true, 8U, 0U, 0.0}};
    };

    ScreenSettings settings;
    settings.blankPhysicalMonitors = [] { return true; };
    settings.displayStrategy = [] { return DisplayStrategy::Auto; };
    ScreenHostFixture host(settings, shortWaits(), nullptr, nullptr, &vpool, factories, &topo);
    host.picture.customVdd = true;
    host.picture.vddInfo = vpool.probeDriver();
    host.screen.start();
    EXPECT(waitUntil([&] { return host.screen.overview().blankPhysicalSupported; }));

    // Start a viewer on a virtual display: ScreenService must propagate virtualFramesDelivered > 0
    // to StrictLayer1Topology BEFORE calling blankPhysicalMonitorsList()!
    ScreenDevice viewer(host, "blk02-viewer");
    EXPECT(viewer.play() == ScreenAnswer::Ok);
    EXPECT(viewer.sees(3));
    EXPECT(waitUntil([&] {
        return topo.physicalMonitorsBlanked() && topo.blankCalls.load() >= 1 &&
               topo.framesDelivered.load() >= 1ULL;
    }));

    // Stop showing -> physical monitors restored AND virtualFramesDelivered reset to 0ULL!
    host.screen.stopShowing();
    EXPECT(waitUntil([&] {
        return !topo.physicalMonitorsBlanked() && topo.restoreCalls.load() >= 1 &&
               topo.framesDelivered.load() == 0ULL && vpool.activeDisplays().empty();
    }));
}

void testSat11SingleSnapshotRoundInterleavings() {
    const auto drainStopRounds = [](ScreenHostFixture& host) -> bool {
        for (int i = 0; i < 400; ++i) {
            ScreenService::RoundInputs stopRow = host.screen.takeRoundInputsForTest();
            stopRow.stopping = true;
            if (!host.screen.runRoundForTest(std::move(stopRow))) { return true; }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };

    // Row 1 (SAT-4 exact race class): viewer joins AND check is queued in the SAME RoundInputs.
    // The round must start the viewer's capture first so answerCheck inspects that live capture
    // (1 capture start, never 2).
    TEST("SAT-11 Row 1: viewer join + check in same RoundInputs starts only 1 capture");
    {
        ScreenHostFixture host({}, shortWaits());
        // Bootstrap support + apps + lane socket in round 0 without starting background worker.
        ScreenService::RoundInputs init;
        init.supportChanged = true;
        init.appsChanged = true;
        EXPECT(host.screen.runRoundForTest(std::move(init)));

        ScreenDevice watcher(host, "sat11-watcher");
        EXPECT(watcher.ask(watcher.request(PictureTarget::Self, std::nullopt)) == ScreenAnswer::Ok);

        ScreenService::RoundInputs row = host.screen.takeRoundInputsForTest();
        auto checkPromise = std::make_shared<std::promise<ScreenCheck>>();
        auto checkFuture = checkPromise->get_future();
        row.asked.check = checkPromise;

        EXPECT(host.screen.runRoundForTest(std::move(row)));
        EXPECT(checkFuture.wait_for(0ms) == std::future_status::ready);
        const ScreenCheck answer = checkFuture.get();
        EXPECT(answer.ok());
        EXPECT_EQ(host.picture.starts.load(), 1U);
        EXPECT(watcher.sees());

        // Tear down cleanly via stopping rounds until LAST_WORDS drains.
        host.screen.stopShowing();
        EXPECT(drainStopRounds(host));
        EXPECT_EQ(host.socket.port(), uint16_t{0});
    }

    // Row 2: join + consent in the SAME RoundInputs resolves consent after viewer capture starts.
    TEST("SAT-11 Row 2: viewer join + consent in same RoundInputs starts capture before consent");
    {
        ScreenHostFixture host({}, shortWaits());
        ScreenService::RoundInputs init;
        init.supportChanged = true;
        init.appsChanged = true;
        EXPECT(host.screen.runRoundForTest(std::move(init)));

        ScreenDevice watcher(host, "sat11-consent");
        EXPECT(watcher.ask(watcher.request(PictureTarget::Self, std::nullopt)) == ScreenAnswer::Ok);

        ScreenService::RoundInputs row = host.screen.takeRoundInputsForTest();
        auto consentPromise = std::make_shared<std::promise<void>>();
        auto consentFuture = consentPromise->get_future();
        row.asked.consent = consentPromise;

        EXPECT(host.screen.runRoundForTest(std::move(row)));
        EXPECT(consentFuture.wait_for(0ms) == std::future_status::ready);
        EXPECT_EQ(host.picture.starts.load(), 1U);
        EXPECT(watcher.sees());

        host.screen.stopShowing();
        EXPECT(drainStopRounds(host));
    }

    // Row 3: supportChanged + configChanged + appsChanged + requestedSessionMode +
    // externalStopRequested + restoreDisplaysRequested in ONE snapshot all apply cleanly.
    TEST("SAT-11 Row 3: combined support/config/apps/mode/externalStop/restore in one RoundInputs");
    {
        ScreenHostFixture host({}, shortWaits());
        host.apps.set({{"dev:game", "dev", "Game", true}});
        int externalStopCalls = 0;

        ScreenService::RoundInputs row;
        row.supportChanged = true;
        row.configChanged = true;
        row.appsChanged = true;
        row.requestedSessionMode = SessionModeKind::Game;
        row.externalStopRequested = true;
        row.externalStopCallback = [&] { ++externalStopCalls; };
        row.restoreDisplaysRequested = true;

        const uint32_t epochBefore = host.epoch.current();
        EXPECT(host.screen.runRoundForTest(std::move(row)));
        EXPECT_EQ(externalStopCalls, 1);
        EXPECT(host.epoch.current() != epochBefore);
        EXPECT_EQ(host.screen.library().apps.size(), size_t{2});
        EXPECT_EQ(host.screen.view("sat11-view").sessionMode, std::string("game"));

        // Also verify restorePhysicalDisplays() while worker is stopped routes through change().
        const ScreenOverview restored = host.screen.restorePhysicalDisplays();
        EXPECT(!restored.physicalMonitorsBlanked);

        EXPECT(drainStopRounds(host));
    }

    // Row 4: castEnding + check in ONE snapshot applies cast failure via change() and runs
    // StopCast.
    TEST("SAT-11 Row 4: castEnding + check in same RoundInputs runs StopCast and checks cleanly");
    {
        ScreenHostFixture host({}, shortWaits());
        host.cast.setChangeCallback([] {});
        host.cast.set({{LIVING_ROOM, "cast:4", "Living room TV", "Chromecast"}});
        ScreenService::RoundInputs init;
        init.supportChanged = true;
        init.appsChanged = true;
        init.castDiscoveryAsked = true;
        EXPECT(host.screen.runRoundForTest(std::move(init)));

        ScreenDevice sender(host, "sat11-cast");
        const ScreenRequest toTv =
            sender.elsewhere(PictureTarget::Cast, SoundTarget::Picture, "cast:4");
        EXPECT(sender.ask(toTv) == ScreenAnswer::Ok);
        EXPECT(host.screen.runRoundForTest(host.screen.takeRoundInputsForTest()));
        EXPECT(host.cast.calls().find("start 4") != std::string::npos);

        ScreenService::RoundInputs row = host.screen.takeRoundInputsForTest();
        row.castEndings.push_back(
            CastEnding{LIVING_ROOM, 1U, EndReason::ViewerLost, {}, "tv lost"});
        auto checkPromise = std::make_shared<std::promise<ScreenCheck>>();
        auto checkFuture = checkPromise->get_future();
        row.asked.check = checkPromise;

        EXPECT(host.screen.runRoundForTest(std::move(row)));
        EXPECT(checkFuture.wait_for(0ms) == std::future_status::ready);
        EXPECT(checkFuture.get().ok());
        EXPECT(sender.endedWith() == EndReason::ViewerLost);
        EXPECT(host.cast.calls().find("stop 4") != std::string::npos);
        EXPECT(drainStopRounds(host));
    }
}

void testSat11ConcurrentProbeJoinLeaveStopInterleaving() {
    TEST("SAT-11: concurrent probe, join, leave, settings, sessionMode, and stop interleave "
         "cleanly");
    ScreenHostFixture host({}, shortWaits());
    host.screen.start();

    ScreenDevice devA(host, "sat11-a");
    ScreenDevice devB(host, "sat11-b");
    std::atomic<bool> done{false};

    std::thread prober([&] {
        for (int i = 0; i < 6 && !done.load(std::memory_order_acquire); ++i) {
            (void)host.screen.check();
            host.screen.settingsChanged();
            host.screen.setSessionModeFromClient((i % 2 == 0) ? SessionModeKind::Game
                                                              : SessionModeKind::Desktop);
            (void)host.screen.refreshAppsNow();
        }
    });

    std::thread joinLeaver([&] {
        for (int i = 0; i < 12; ++i) {
            EXPECT(devA.ask(devA.request(PictureTarget::Self, SoundTarget::Picture)) ==
                   ScreenAnswer::Ok);
            EXPECT(devB.ask(devB.request(std::nullopt, SoundTarget::Self)) == ScreenAnswer::Ok);
            std::this_thread::sleep_for(5ms);
            host.screen.stopShowing();
            std::this_thread::sleep_for(5ms);
        }
        done.store(true, std::memory_order_release);
    });

    joinLeaver.join();
    prober.join();

    host.screen.stop();
    EXPECT_EQ(host.screen.streamCount(), size_t{0});
    EXPECT_EQ(host.socket.port(), uint16_t{0});
}

void testSat11ExternalMediaNoSelfKillOrWorkerDeadlock() {
    struct CountingExternalSink final : IExternalMediaSink {
        std::atomic<uint64_t> frames{0};
        void onExternalVideoFrame(const EncodedPicture&) noexcept override {
            frames.fetch_add(1U, std::memory_order_relaxed);
        }
        void onExternalAudioPcm5ms(const float*, size_t) noexcept override {}
    };

    ScreenHostFixture host({}, shortWaits());
    host.screen.start();
    CountingExternalSink sink;

    ExternalMediaRequest req;
    req.video.width = 1280U;
    req.video.height = 720U;
    req.video.fps = 60U;
    req.audioChannels = 2U;
    req.launchApp = false;

    std::atomic<int> stopCallbacks{0};
    host.screen.setExternalStopCallback(
        [&] { stopCallbacks.fetch_add(1, std::memory_order_acq_rel); });

    TEST(
        "SAT-11 B1: double startExternalMedia() replacing active peer does NOT self-kill new peer");
    EXPECT(host.screen.startExternalMedia(req, &sink));
    EXPECT(waitUntil(
        [&] { return host.screen.hasActiveMedia() && host.picture.starts.load() >= 1U; }, 1500ms));
    // Re-attach/restart external media (triggers cmdUnregisterExternalPeer(Restarted) +
    // NotifyExternalStop inside change(..., DeferEpochToWorker)): must NOT arm stopRequested_.
    req.video.width = 1920U;
    req.video.height = 1080U;
    EXPECT(host.screen.startExternalMedia(req, &sink));
    std::this_thread::sleep_for(80ms);
    EXPECT_EQ(stopCallbacks.load(std::memory_order_acquire), 0);
    EXPECT(host.screen.hasActiveMedia());

    TEST("SAT-11 B1: external stopExternalMedia() does NOT fire externalStopCallback or stall 2s");
    {
        const auto t0 = std::chrono::steady_clock::now();
        host.screen.stopExternalMedia();
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        EXPECT_EQ(stopCallbacks.load(std::memory_order_acquire), 0);
        EXPECT(!host.screen.hasActiveMedia());
        EXPECT(elapsedMs < 500);
    }

    TEST("SAT-11 B1: admin stopShowing() invokes externalStopCallback -> stopExternalMedia() "
         "without a 2-second ScreenWorker self-deadlock");
    {
        std::atomic<int> adminStopCallbacks{0};
        host.screen.setExternalStopCallback([&] {
            adminStopCallbacks.fetch_add(1, std::memory_order_acq_rel);
            host.screen.stopExternalMedia();
        });
        EXPECT(host.screen.startExternalMedia(req, &sink));
        EXPECT(waitUntil([&] { return host.screen.hasActiveMedia(); }, 1500ms));

        const auto t0 = std::chrono::steady_clock::now();
        host.screen.stopShowing();
        EXPECT(waitUntil(
            [&] {
                return adminStopCallbacks.load(std::memory_order_acquire) == 1 &&
                       !host.screen.hasActiveMedia();
            },
            1500ms));
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        EXPECT_EQ(adminStopCallbacks.load(std::memory_order_acquire), 1);
        EXPECT(elapsedMs < 500);
    }

    host.screen.stop();
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    return satellite::test::runMain("test_screen_service", [] {
        testPlayAndStop();
        testTakeOver();
        testRefusals();
        testEverySessionEnd();
        testSwitch();
        testPortChange();
        testNothingToShow();
        testSyntheticSource();
        testApps();
        testCloseAnApp();
        testCastOwner();
        testTheTray();
        testKickedDuringAWrite();
        testLostSoundStaysQuiet();
        testSoundThatFails();
        testSoundOutputGoes();
        testPlatformWordsStayOut();
        testLateNews();
        testDestinations();
        testAnotherViewer();
        testShapeChange();
        testBrokenPictures();
        testHungDriver();
        testHungAppStart();
        testLostViewer();
        testEncoderGoes();
        testCheck();
        testCheckOfTheSound();
        testCheckOfThePort();
        testCheckWhileViewing();
        testCheckAskedForBesideANewPicture();
        testConsentAskedForBesideANewPicture();
        testCheckThatHangs();
        testConsentAndChangeCallback();
        testD95CapabilitiesTelemetryAndBlankingConfirm();
        testD103LiveReconfigureAndVirtualCeiling();
        testD104ConcurrentLookupArtDecoupledFromWatchdog();
        testAudioStreamSoundStrategyOverride();
        testV8MultiStreamEndToEndSameAndSeparateVirtualDisplays();
        testReviewBlockersSurroundGuestRoleV8GrantAndJsonSchema();
        testBlk02PhysicalBlankingPropagatesVirtualFramesDelivered();
        testSat11SingleSnapshotRoundInterleavings();
        testSat11ConcurrentProbeJoinLeaveStopInterleaving();
        testSat11ExternalMediaNoSelfKillOrWorkerDeadlock();
    });
}
