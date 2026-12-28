// SPDX-License-Identifier: LGPL-3.0-or-later
// The rules of the screen API, with no server and no screen.
#include "screen_test_support.h"

#include "core/screen/app_table.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/screen_director.h"
#include "test_util.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace satellite::screen;
using satellite::screen::test::need;

namespace {

constexpr DeviceRef PHONE = 11;
constexpr DeviceRef TV = 22;
constexpr DeviceRef TABLET = 33;
constexpr CastRef CAST = 7;
constexpr AppRef STEAM = 1;
constexpr AppRef PLAYNITE = 2;
constexpr AppRef TERMINAL = 3; // one no list of the contract's names holds
constexpr uint64_t SECOND = 1'000'000;

HostScreen host1080() {
    HostScreen host;
    host.width = 1920;
    host.height = 1080;
    host.refreshHz = 60;
    host.encoderCount = 2;
    host.encoders[0] = {VideoCodec::H264, 4096, 4096};
    host.encoders[1] = {VideoCodec::Hevc, 8192, 8192};
    host.hasAes = true;
    return host;
}

ViewerDescriptor viewerAt(uint16_t port) {
    ViewerDescriptor viewer;
    viewer.port = port;
    viewer.videoCount = 2;
    viewer.video[0] = {VideoCodec::Hevc, 3840, 2160, 120};
    viewer.video[1] = {VideoCodec::H264, 1920, 1080, 60};
    viewer.displayWidth = 3840;
    viewer.displayHeight = 2160;
    viewer.displayRefreshHz = 120;
    viewer.maxAudioChannels = 2;
    viewer.runsAes256Gcm = true;
    return viewer;
}

ViewerDescriptor silentViewer() {
    ViewerDescriptor viewer = viewerAt(5000);
    viewer.maxAudioChannels = 0;
    return viewer;
}

ViewerDescriptor blindViewer() {
    ViewerDescriptor viewer = viewerAt(5000);
    viewer.videoCount = 0;
    return viewer;
}

// What a write leaves out.
constexpr std::nullopt_t STAYS = std::nullopt;

ScreenPut play(AppRef app, std::optional<PictureTarget> video, std::optional<SoundTarget> audio,
               const ViewerDescriptor& viewer = viewerAt(5000)) {
    ScreenPut write;
    write.app = app;
    write.video = video;
    write.audio = audio;
    write.viewer = viewer;
    return write;
}

// A write that says one thing: no app, and no viewer unless one is given.
ScreenPut only(std::optional<PictureTarget> video, std::optional<SoundTarget> audio) {
    ScreenPut write;
    write.video = video;
    write.audio = audio;
    return write;
}
ScreenPut muteWrite() { return only(STAYS, SoundTarget::None); }
ScreenPut stopWrite() { return only(PictureTarget::None, STAYS); }

AppPresences apps(bool steamRunning, bool playniteRunning = false) {
    AppPresences out{};
    out[STEAM] = {true, steamRunning};
    out[PLAYNITE] = {true, playniteRunning};
    return out;
}

struct Pc {
    ScreenEpoch epoch{100};
    ScreenDirector director{epoch};
    uint32_t nextStream = 1000;
    uint64_t nowUs = SECOND;
    ScreenEffects last;

    explicit Pc(bool steamRunning = false) {
        director.setApps(apps(steamRunning));
        director.setHostScreen(host1080(), nextStream++);
    }
    PutResult put(DeviceRef device, const ScreenPut& write) {
        const auto out = director.put(device, write, nextStream++, nowUs);
        last = out.effects;
        return out.result;
    }
    CloseResult close(DeviceRef device, AppRef app, bool force = false) {
        const auto out = director.closeApp(device, app, nowUs, force);
        last = out.effects;
        return out.result;
    }
    bool isClosing(AppRef app) const { return director.view(PHONE).closing[app]; }
    AppCloseState closeStateOf(AppRef app) const { return director.view(PHONE).closeState[app]; }
    const ScreenEffect* effect(ScreenEffectKind kind) const {
        const auto it = std::find_if(last.begin(), last.end(),
                                     [kind](const ScreenEffect& e) { return e.kind == kind; });
        return it == last.end() ? nullptr : it;
    }
    bool ended(uint32_t stream, EndReason reason) const {
        return std::any_of(last.begin(), last.end(), [&](const ScreenEffect& e) {
            return e.kind == ScreenEffectKind::EndStream && e.stream == stream &&
                   e.reason == reason;
        });
    }
    uint32_t streamOf(DeviceRef device) const {
        const ScreenView view = director.view(device);
        return view.stream ? view.stream->id : 0;
    }
    StreamParams paramsOf(DeviceRef device) const {
        return need(director.view(device).stream).params;
    }
    bool isAt(DeviceRef device, Where video, Where audio) const {
        const ScreenView view = director.view(device);
        return view.video == video && view.audio == audio;
    }
    bool endedAs(DeviceRef device, EndReason reason) const {
        const ScreenView view = director.view(device);
        return view.ended && view.ended->reason == reason;
    }
    bool endedAs(DeviceRef device, EndReason reason, EndedWhat what) const {
        const ScreenView view = director.view(device);
        return view.ended && view.ended->reason == reason && view.ended->what == what;
    }
    SoundRouteKind route() const { return director.view(PHONE).soundRoute; }
};

void testAppTable() {
    const auto nothingNamed = [](AppRef) { return false; };
    const FoundApp steam{"steamBigPicture", "steamBigPicture", "Steam Big Picture", false};
    const FoundApp editor{"dev:editor", "dev", "Editor", true};

    TEST("table: the desktop is there with nothing found, whatever a detector says of it");
    AppTable table;
    EXPECT(table.find("desktop") == DESKTOP_APP);
    EXPECT_EQ(table.shown().size(), size_t{1});
    table.update({{"desktop", "desktop", "Desktop", false}}, nothingNamed);
    EXPECT(table.presences()[DESKTOP_APP] == (AppPresence{true, true}));

    TEST("table: an app of any kind has a number, and its strings stay in the table");
    table.update({steam, editor}, nothingNamed);
    const AppRef dev = need(table.find("dev:editor"));
    EXPECT(dev != DESKTOP_APP && dev != need(table.find("steamBigPicture")));
    EXPECT_EQ(table.entry(dev).kind, std::string("dev"));
    EXPECT_EQ(table.entry(dev).name, std::string("Editor"));
    EXPECT(table.presences()[dev] == (AppPresence{true, true}));
    EXPECT(!table.find("Desktop") && !table.find("") && !table.find("playnite"));

    TEST("table: the order is the port's, and the desktop comes first when it is not listed");
    EXPECT_EQ(table.shown().size(), size_t{3});
    EXPECT(table.shown()[0] == DESKTOP_APP && table.shown()[2] == dev);

    TEST("table: a new order or a new name is a change a view shows; the same list is none");
    const uint32_t revision = table.revision();
    table.update({steam, editor}, nothingNamed);
    EXPECT_EQ(table.revision(), revision);
    table.update({editor, steam}, nothingNamed);
    EXPECT(table.revision() != revision);
    EXPECT(need(table.find("dev:editor")) == dev);

    TEST("table: an app that left keeps its number and its strings while something names it");
    const auto devNamed = [dev](AppRef app) { return app == dev; };
    const FoundApp other{"dev:other", "dev", "Other", false};
    table.update({steam, other}, devNamed);
    EXPECT(!table.find("dev:editor"));
    EXPECT_EQ(table.entry(dev).id, std::string("dev:editor"));
    EXPECT(need(table.find("dev:other")) != dev);
    EXPECT(table.presences()[dev] == AppPresence{});

    TEST("table: one that comes back has the number it had");
    table.update({steam, other, editor}, devNamed);
    EXPECT(need(table.find("dev:editor")) == dev);

    TEST("table: a number nothing names is free for another app");
    table.update({steam, other}, nothingNamed);
    table.update({steam, other, {"dev:third", "dev", "Third", false}}, nothingNamed);
    EXPECT(need(table.find("dev:third")) == dev);

    TEST("table: sixteen apps with the desktop; the seventeenth is left out and counted");
    std::vector<FoundApp> many;
    for (int i = 1; i <= 16; i++) {
        many.push_back({"dev:" + std::to_string(i), "dev", "App", false});
    }
    AppTable full;
    EXPECT_EQ(full.update(many, nothingNamed), size_t{1});
    EXPECT_EQ(full.shown().size(), MAX_APPS);
    EXPECT(full.find("dev:15").has_value());
    EXPECT(!full.find("dev:16"));

    TEST("table: an id twice or an empty one is one app or none");
    AppTable odd;
    odd.update({steam, steam, {"", "dev", "Nameless", true}}, nothingNamed);
    EXPECT_EQ(odd.shown().size(), size_t{2});
}

void testOpenList() {
    TEST("a fourth app of a kind nobody knows starts, runs and ends like any other");
    Pc pc;
    AppPresences four = apps(false);
    four[TERMINAL] = {true, false};
    pc.director.setApps(four);
    EXPECT(pc.put(PHONE, play(TERMINAL, PictureTarget::Self, SoundTarget::Picture)) ==
           PutResult::Ok);
    EXPECT(pc.effect(ScreenEffectKind::StartApp)->app == TERMINAL);
    four[TERMINAL].running = true;
    pc.director.setApps(four);
    EXPECT(!pc.director.view(PHONE).appStarting);
    four[TERMINAL].running = false;
    pc.director.setApps(four);
    EXPECT(pc.endedAs(PHONE, EndReason::AppExited));
    EXPECT(need(pc.director.view(PHONE).ended).app == TERMINAL);

    TEST("the current app leaves the list: exited, whether it ran or was still starting");
    for (const bool running : {true, false}) {
        Pc gone;
        AppPresences list = apps(false);
        list[TERMINAL] = {true, running};
        gone.director.setApps(list);
        gone.put(TV, play(TERMINAL, PictureTarget::Self, SoundTarget::Picture));
        const uint32_t stream = gone.streamOf(TV);
        // A detector that forgets to say it stopped changes nothing.
        list[TERMINAL] = {false, true};
        gone.last = gone.director.setApps(list);
        EXPECT(gone.ended(stream, EndReason::AppExited));
        EXPECT(!gone.director.view(TV).app);
        // Nothing waits for its start any more: only the ending's lapse is due.
        gone.director.tick(gone.nowUs);
        EXPECT_EQ(need(gone.director.nextDueUs()), gone.nowUs + 600 * SECOND);
        EXPECT(gone.director.view(TV).apps[TERMINAL] == AppPresence{});
    }

    TEST("an app is named while it is current or an ending says it, and not after");
    Pc named;
    named.director.setApps(four);
    EXPECT(!named.director.names(TERMINAL));
    named.put(TV, play(TERMINAL, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(named.director.names(TERMINAL));
    named.director.setApps(apps(false));
    EXPECT(!named.director.view(TV).app);
    EXPECT(named.director.names(TERMINAL));
    named.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(!named.director.names(TERMINAL));

    TEST("a list that only reads differently moves the epoch and nothing else");
    const uint32_t before = named.epoch.current();
    EXPECT(named.director.setApps(apps(false), 1).empty());
    EXPECT(named.epoch.current() != before);
    const uint32_t settled = named.epoch.current();
    EXPECT(named.director.setApps(apps(false), 1).empty());
    EXPECT_EQ(named.epoch.current(), settled);

    TEST("the last of sixteen can be played, and a number past them is no app");
    Pc last;
    AppPresences all{};
    all.fill({true, true});
    last.director.setApps(all);
    const auto top = static_cast<AppRef>(MAX_APPS - 1);
    EXPECT(last.put(TV, play(top, PictureTarget::Self, SoundTarget::Picture)) == PutResult::Ok);
    EXPECT(last.effect(ScreenEffectKind::BringAppForward)->app == top);
    const ScreenPut past =
        play(static_cast<AppRef>(MAX_APPS), PictureTarget::Self, SoundTarget::Picture);
    EXPECT(last.put(TV, past) == PutResult::UnknownApp);
}

void testParams() {
    TEST("codec: the viewer's first the host can encode");
    HostScreen host = host1080();
    const ViewerDescriptor viewer = viewerAt(1);
    EXPECT(need(pickVideo(viewer, host)).codec == VideoCodec::Hevc);
    host.encoderCount = 1;
    EXPECT(need(pickVideo(viewer, host)).codec == VideoCodec::H264);
    host.encoderCount = 0;
    EXPECT(!pickVideo(viewer, host));

    TEST("codec: an encoder too small for the picture is not one that can encode it");
    host = host1080();
    host.encoders[1] = {VideoCodec::Hevc, 1280, 720};
    EXPECT(need(pickVideo(viewer, host)).codec == VideoCodec::H264);

    struct Case {
        uint32_t w, h, maxW, maxH, displayW, displayH, outW, outH;
    };
    TEST("size: inside both boxes, aspect kept, both sides even, never scaled up");
    for (const Case& c : {Case{1920, 1080, 3840, 2160, 3840, 2160, 1920, 1080},
                          Case{3840, 2160, 1920, 1080, 3840, 2160, 1920, 1080},
                          Case{3840, 2160, 3840, 2160, 2400, 1080, 1920, 1080},
                          Case{3440, 1440, 1920, 1080, 1920, 1080, 1920, 804},
                          Case{1366, 768, 1280, 720, 1280, 720, 1280, 720},
                          Case{1367, 769, 4000, 4000, 4000, 4000, 1366, 768},
                          Case{1080, 1920, 1920, 1080, 1920, 1080, 608, 1080},
                          Case{20000, 10, 1920, 1080, 1920, 1080, 1920, 2}}) {
        host = host1080();
        host.width = c.w;
        host.height = c.h;
        ViewerDescriptor v = viewer;
        v.videoCount = 1;
        v.video[0] = {VideoCodec::H264, c.maxW, c.maxH, 60};
        v.displayWidth = c.displayW;
        v.displayHeight = c.displayH;
        const auto video = need(pickVideo(v, host));
        EXPECT_EQ(video.width, c.outW);
        EXPECT_EQ(video.height, c.outH);
    }

    TEST("size: any source and box stay inside, even and in proportion");
    satellite::test::SplitMix64 random{0x512E};
    host = host1080();
    for (int i = 0; i < 20000; i++) {
        host.width = 200 + static_cast<uint32_t>(random() % 3800);
        host.height = 200 + static_cast<uint32_t>(random() % 3800);
        ViewerDescriptor v = viewer;
        v.video[0].maxWidth = 200 + static_cast<uint32_t>(random() % 4000);
        v.video[0].maxHeight = 200 + static_cast<uint32_t>(random() % 4000);
        const VideoParams p = need(pickVideo(v, host));
        EXPECT(p.width <= std::min({host.width, v.video[0].maxWidth, v.displayWidth}));
        EXPECT(p.height <= std::min({host.height, v.video[0].maxHeight, v.displayHeight}));
        EXPECT(p.width % 2 == 0 && p.height % 2 == 0);
        const double skew = double(p.width) * host.height - double(p.height) * host.width;
        EXPECT(std::abs(skew) <= 2.0 * std::max(host.width, host.height));
    }

    TEST("rate: the lowest of the three");
    host = host1080();
    host.refreshHz = 144;
    EXPECT_EQ(need(pickVideo(viewer, host)).fps, 120U);
    ViewerDescriptor slow = viewer;
    slow.displayRefreshHz = 50;
    EXPECT_EQ(need(pickVideo(slow, host)).fps, 50U);

    TEST("bitrate: by size, rate and codec, inside a floor and a cap");
    const PictureRates hd = pickRates({VideoCodec::H264, 1920, 1080, 60});
    EXPECT(hd.startBps > 15'000'000 && hd.startBps < 25'000'000);
    EXPECT(hd.floorBps < hd.startBps && hd.startBps < hd.capBps);
    EXPECT(pickRates({VideoCodec::Hevc, 1920, 1080, 60}).startBps < hd.startBps);
    EXPECT_EQ(pickRates({VideoCodec::H264, 64, 64, 1}).startBps, uint64_t{2'000'000});
    EXPECT_EQ(pickRates({VideoCodec::H264, 7680, 4320, 240}).startBps, uint64_t{150'000'000});

    TEST("cipher, reports and channels");
    EXPECT(pickCipher(viewer, host) == MediaCipher::Aes256Gcm);
    host.hasAes = false;
    EXPECT(pickCipher(viewer, host) == MediaCipher::ChaCha20Poly1305);
    slow.runsAes256Gcm = false;
    EXPECT(pickCipher(slow, host1080()) == MediaCipher::ChaCha20Poly1305);
    EXPECT_EQ(int{pickReportEveryFrames(ViewerLink::Wifi)}, 4);
    EXPECT_EQ(int{pickReportEveryFrames(ViewerLink::Usb)}, 1);
    EXPECT_EQ(int{pickReportEveryFrames(ViewerLink::Ethernet)}, 1);
}

void testStart() {
    TEST("nothing on: desktop listed and running, no app, nowhere");
    Pc pc;
    ScreenView view = pc.director.view(PHONE);
    EXPECT(view.apps[0].installed && view.apps[0].running);
    EXPECT(!view.app && !view.stream && !view.ended);
    EXPECT(pc.isAt(PHONE, Where::None, Where::None));

    TEST("an app that is not running is started, and the picture comes at once");
    const uint32_t before = view.epoch;
    EXPECT(pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture)) == PutResult::Ok);
    EXPECT(pc.effect(ScreenEffectKind::StartApp) != nullptr);
    const ScreenEffect* made = pc.effect(ScreenEffectKind::MakeStream);
    EXPECT(made != nullptr);
    if (made != nullptr) {
        EXPECT_EQ(made->device, PHONE);
        EXPECT(made->params.video.has_value());
        EXPECT_EQ(int{made->params.audioChannels}, 2);
        EXPECT_EQ(int{made->params.viewerPort}, 5000);
    }
    view = pc.director.view(PHONE);
    EXPECT(view.epoch != before);
    EXPECT(view.app == STEAM && view.appStarting);
    EXPECT(pc.isAt(PHONE, Where::Self, Where::Self));
    EXPECT(pc.isAt(TV, Where::Other, Where::Other));
    EXPECT(!pc.director.view(TV).stream);

    TEST("a retried write starts nothing twice and replaces the stream");
    const uint32_t first = pc.streamOf(PHONE);
    pc.nowUs += 30 * SECOND;
    pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.effect(ScreenEffectKind::StartApp) == nullptr);
    EXPECT(pc.ended(first, EndReason::Restarted));
    EXPECT_EQ(pc.effect(ScreenEffectKind::MakeStream)->replaces, first);
    EXPECT(pc.streamOf(PHONE) != first && pc.streamOf(PHONE) != 0);
    EXPECT(!pc.director.view(PHONE).ended);
    EXPECT(pc.director.nextDueUs() == 121 * SECOND);

    TEST("seen running: no longer starting");
    pc.last = pc.director.setApps(apps(true));
    EXPECT(pc.last.empty());
    EXPECT(!pc.director.view(PHONE).appStarting);
    EXPECT(!pc.director.nextDueUs());

    TEST("an app that runs is brought forward");
    pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.effect(ScreenEffectKind::BringAppForward) != nullptr);
    EXPECT(pc.effect(ScreenEffectKind::StartApp) == nullptr);

    TEST("another app does not close the one before");
    pc.put(PHONE, play(PLAYNITE, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.effect(ScreenEffectKind::AskAppToClose) == nullptr);
    EXPECT(pc.effect(ScreenEffectKind::StartApp)->app == PLAYNITE);
    EXPECT(pc.director.view(PHONE).apps[1].running);
}

void testStartFails() {
    TEST("not seen within 120 s: the desktop becomes current and the picture stays");
    Pc pc;
    pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t stream = pc.streamOf(PHONE);
    EXPECT(pc.director.tick(pc.nowUs + 119 * SECOND).empty());
    EXPECT(pc.director.view(PHONE).app == STEAM);
    EXPECT(pc.director.tick(pc.nowUs + 120 * SECOND).empty());
    EXPECT(pc.director.view(PHONE).app == DESKTOP_APP);
    EXPECT(!pc.director.view(PHONE).appStarting);
    EXPECT_EQ(pc.streamOf(PHONE), stream);

    TEST("cannot start at all: everything stops with launchFailed");
    Pc bad;
    bad.put(PHONE, play(PLAYNITE, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t id = bad.streamOf(PHONE);
    EXPECT(bad.director.appStartFailed(STEAM).empty());
    bad.last = bad.director.appStartFailed(PLAYNITE);
    EXPECT(bad.ended(id, EndReason::LaunchFailed));
    const ScreenView view = bad.director.view(PHONE);
    EXPECT(!view.app && !view.stream);
    const ScreenView::Ended ended = need(view.ended);
    EXPECT(ended.reason == EndReason::LaunchFailed);
    EXPECT(ended.app == PLAYNITE);
    EXPECT_EQ(ended.epoch, view.epoch);
}

void testExit() {
    TEST("the current app exits: every device stops, app is null, the epoch moves");
    Pc pc(true);
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    const uint32_t tv = pc.streamOf(TV);
    const uint32_t phone = pc.streamOf(PHONE);
    EXPECT(tv != 0 && phone != 0);
    const uint32_t before = pc.epoch.current();
    pc.last = pc.director.setApps(apps(false));
    EXPECT(pc.ended(tv, EndReason::AppExited));
    EXPECT(pc.ended(phone, EndReason::AppExited));
    EXPECT(pc.epoch.current() != before);
    EXPECT(pc.endedAs(TV, EndReason::AppExited) && pc.endedAs(PHONE, EndReason::AppExited));
    EXPECT(!pc.endedAs(TABLET, EndReason::AppExited));
    EXPECT(!pc.director.view(TV).app);

    TEST("another app exiting changes the list and nothing else");
    Pc two;
    two.director.setApps(apps(true, true));
    two.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(two.director.setApps(apps(true, false)).empty());
    EXPECT(two.streamOf(TV) != 0);
}

void testTakeOver() {
    TEST("a second device takes the picture over and the first is told why");
    Pc pc;
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t phone = pc.streamOf(PHONE);
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.ended(phone, EndReason::TakenOver));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Other));

    TEST("ended is cleared when the device views again");
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(!pc.director.view(PHONE).ended);
    EXPECT(pc.endedAs(TV, EndReason::TakenOver));

    TEST("the picture alone is taken: the sound goes with it, as its route says");
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, STAYS));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
    EXPECT(pc.isAt(TV, Where::Self, Where::Self));

    TEST("a device that holds the sound keeps it, on its stream, as the picture moves");
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::Self));
    const uint32_t before = pc.streamOf(PHONE);
    pc.put(TABLET, play(DESKTOP_APP, PictureTarget::Self, STAYS));
    EXPECT_EQ(pc.streamOf(PHONE), before);
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
    EXPECT(pc.isAt(TABLET, Where::Self, Where::Other));
}

void testSound() {
    TEST("a phone takes the sound of the picture on a TV, and hands it back");
    Pc pc;
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t tv = pc.streamOf(TV);
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::Self));
    EXPECT_EQ(pc.streamOf(TV), tv);
    const ScreenEffect* off = pc.effect(ScreenEffectKind::SetSound);
    EXPECT(off != nullptr && off->stream == tv && !off->sound);
    const uint32_t phone = pc.streamOf(PHONE);
    EXPECT(!pc.paramsOf(PHONE).video);
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::Picture));
    EXPECT(pc.ended(phone, EndReason::Stopped));
    const ScreenEffect* on = pc.effect(ScreenEffectKind::SetSound);
    EXPECT(on != nullptr && on->stream == tv && on->sound);
    EXPECT(pc.isAt(TV, Where::Self, Where::Self));

    TEST("a third device takes the sound: the second stops, the first keeps the picture");
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::Self));
    const uint32_t second = pc.streamOf(PHONE);
    pc.put(TABLET, play(DESKTOP_APP, STAYS, SoundTarget::Self));
    EXPECT(pc.ended(second, EndReason::TakenOver));
    EXPECT_EQ(pc.streamOf(TV), tv);

    TEST("an app alone, with nothing anywhere, is nothing anywhere");
    Pc alone;
    EXPECT(alone.put(PHONE, play(DESKTOP_APP, STAYS, STAYS)) == PutResult::Ok);
    EXPECT(alone.isAt(PHONE, Where::None, Where::None));
    alone.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t own = alone.streamOf(PHONE);
    alone.put(PHONE, stopWrite());
    EXPECT(alone.ended(own, EndReason::Stopped));
    EXPECT(alone.isAt(PHONE, Where::None, Where::None));

    TEST("a viewer that plays no sound gets the picture, and the sound is nowhere");
    const ScreenPut silent =
        play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture, silentViewer());
    EXPECT(alone.put(PHONE, silent) == PutResult::Ok);
    EXPECT(alone.isAt(PHONE, Where::Self, Where::None));
}

void testKeep() {
    TEST("keep: same stream, no viewer needed, and the sound starts or stops on it");
    Pc pc;
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t id = pc.streamOf(PHONE);
    ScreenPut mute = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::None);
    mute.keep = id;
    mute.viewer.reset();
    EXPECT(pc.put(PHONE, mute) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), id);
    EXPECT(pc.effect(ScreenEffectKind::MakeStream) == nullptr);
    EXPECT(!pc.effect(ScreenEffectKind::SetSound)->sound);

    TEST("keep: the same port and salt are the same viewer, and the rest of it is ignored");
    mute.viewer = blindViewer();
    mute.audio = SoundTarget::Picture;
    EXPECT(pc.put(PHONE, mute) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), id);

    TEST("keep: another port or another salt is another viewer, and replaces the stream");
    for (const bool port : {true, false}) {
        ScreenPut other = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
        other.keep = pc.streamOf(PHONE);
        other.viewer = need(mute.viewer);
        other.viewer->videoCount = 2;
        if (port) other.viewer->port++;
        if (!port) other.viewer->salt[3]++;
        EXPECT(pc.put(PHONE, other) == PutResult::Ok);
        EXPECT(pc.ended(other.keep, EndReason::Restarted));
        const ScreenEffect* made = pc.effect(ScreenEffectKind::MakeStream);
        EXPECT(made != nullptr && made->viewerSalt == other.viewer->salt);
        mute.viewer = other.viewer;
    }
    const uint32_t last = pc.streamOf(PHONE);

    TEST("keep: an id that is not the caller's live stream makes a new one");
    ScreenPut stale = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    stale.keep = last + 500;
    pc.put(PHONE, stale);
    EXPECT(pc.streamOf(PHONE) != last);
    EXPECT(pc.ended(last, EndReason::Restarted));
    const uint32_t phones = pc.streamOf(PHONE);
    ScreenPut thief = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    thief.keep = phones;
    pc.put(TV, thief);
    EXPECT(pc.streamOf(TV) != phones);

    TEST("keep: a sound stream that gains the picture keeps its id");
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::Self));
    const uint32_t sound = pc.streamOf(PHONE);
    ScreenPut both = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Self);
    both.keep = sound;
    both.viewer.reset();
    EXPECT(pc.put(PHONE, both) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), sound);
    EXPECT(pc.paramsOf(PHONE).video.has_value());
}

void testRefusals() {
    TEST("a refused write changes nothing");
    Pc pc;
    AppPresences noSteam = apps(false);
    noSteam[STEAM] = {};
    pc.director.setApps(noSteam);
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t epoch = pc.epoch.current();
    const auto refused = [&](const ScreenPut& write, PutResult expected) {
        EXPECT(pc.put(PHONE, write) == expected);
        EXPECT(pc.last.empty());
        EXPECT_EQ(pc.epoch.current(), epoch);
        EXPECT(pc.isAt(TV, Where::Self, Where::Self));
    };
    ScreenPut write = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    write.app = UNLISTED_APP;
    refused(write, PutResult::UnknownApp);
    refused(play(STEAM, PictureTarget::Self, SoundTarget::Picture), PutResult::UnknownApp);
    refused(play(DESKTOP_APP, PictureTarget::Cast, SoundTarget::Picture), PutResult::UnknownTarget);
    write = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    write.viewer.reset();
    refused(write, PutResult::ViewerNeeded);
    write.app = STEAM; // what is not a write is said before what the PC does not list
    refused(write, PutResult::ViewerNeeded);
    write.app.reset();
    write.keep = pc.streamOf(TV); // another device's
    refused(write, PutResult::ViewerNeeded);
    refused(play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture, blindViewer()),
            PutResult::NothingPlayable);
    refused(play(DESKTOP_APP, STAYS, SoundTarget::Self, silentViewer()),
            PutResult::NothingPlayable);

    TEST("a kept stream whose viewer plays no sound cannot be left with the sound alone");
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture, silentViewer()));
    const uint32_t own = pc.streamOf(PHONE);
    ScreenPut alone = play(DESKTOP_APP, PictureTarget::None, SoundTarget::Self);
    alone.keep = own;
    alone.viewer.reset();
    EXPECT(pc.put(PHONE, alone) == PutResult::NothingPlayable);
    EXPECT_EQ(pc.streamOf(PHONE), own);

    TEST("nor does an id it no longer has stand for a viewer");
    ScreenPut here = only(PictureTarget::Self, STAYS);
    here.keep = own + 500;
    EXPECT(pc.put(PHONE, here) == PutResult::ViewerNeeded);
    EXPECT_EQ(pc.streamOf(PHONE), own);
}

void testStops() {
    TEST("stopping your own picture: END says stopped, the desktop is no longer current, and "
         "the device that stopped it reads no ending");
    Pc pc(true);
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    ScreenPut none = play(DESKTOP_APP, PictureTarget::None, SoundTarget::Picture);
    none.viewer.reset();
    const uint32_t own = pc.streamOf(PHONE);
    pc.put(PHONE, none);
    EXPECT(pc.ended(own, EndReason::Stopped));
    EXPECT(!pc.director.view(PHONE).ended);
    EXPECT(!pc.director.view(PHONE).app);

    TEST("stopping another's: stopped, not taken over; a started app stays current");
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    none.app = STEAM;
    pc.put(PHONE, none);
    EXPECT(pc.endedAs(TV, EndReason::Stopped));
    EXPECT(pc.director.view(PHONE).app == STEAM);

    TEST("the switch, the operator and shutdown: each with its reason, the app keeps running");
    for (const EndReason reason :
         {EndReason::DisabledByHost, EndReason::Stopped, EndReason::Shutdown}) {
        Pc each(true);
        each.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
        const uint32_t stream = each.streamOf(TV);
        each.last = each.director.stopEverywhere(reason);
        EXPECT(each.ended(stream, reason));
        EXPECT(each.endedAs(TV, reason));
        EXPECT(each.effect(ScreenEffectKind::AskAppToClose) == nullptr);
        EXPECT(each.director.view(TV).app == STEAM);
    }

    TEST("a session that ends takes its own streams and no other's");
    Pc two(true);
    two.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    two.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    const uint32_t tv = two.streamOf(TV);
    const uint32_t phone = two.streamOf(PHONE);
    two.last = two.director.sessionEnded(PHONE, EndReason::SessionClosed);
    EXPECT(two.ended(phone, EndReason::SessionClosed));
    EXPECT_EQ(two.streamOf(TV), tv);
    EXPECT(two.director.sessionEnded(TABLET, EndReason::SessionClosed).empty());

    TEST("a stream that fails stops where it was, with its reason");
    two.last = two.director.streamFailed(tv, EndReason::CaptureFailed);
    EXPECT(two.endedAs(TV, EndReason::CaptureFailed));
    EXPECT(two.director.streamFailed(tv, EndReason::CaptureFailed).empty());
    EXPECT(two.director.streamFailed(0, EndReason::CaptureFailed).empty());

    TEST("an unpaired device leaves no record");
    two.director.forgetDevice(TV);
    EXPECT(!two.director.view(TV).ended);
}

void testOwnEndings() {
    ScreenPut none = play(STEAM, PictureTarget::None, SoundTarget::None);
    none.viewer.reset();

    Pc pc(true);
    TEST("a device that leaves the sound where another has the picture reads no ending");
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Picture));
    EXPECT_EQ(pc.streamOf(PHONE), 0U);
    EXPECT(!pc.director.view(PHONE).ended);

    TEST("an older ending survives the device stopping a picture that is elsewhere");
    pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
    pc.put(PHONE, none);
    EXPECT(pc.endedAs(TV, EndReason::Stopped));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
}

void testCloseAnApp() {
    TEST("closing asks a running app and leaves the picture, the sound and the current app");
    Pc pc(true);
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    const uint32_t tv = pc.streamOf(TV);
    const uint32_t phone = pc.streamOf(PHONE);
    const uint32_t before = pc.epoch.current();
    EXPECT(pc.close(PHONE, STEAM) == CloseResult::Ok);
    EXPECT_EQ(pc.last.size(), size_t{1});
    const ScreenEffect* asks = pc.effect(ScreenEffectKind::AskAppToClose);
    EXPECT(asks != nullptr && asks->app == STEAM);
    EXPECT(pc.isClosing(STEAM) && !pc.isClosing(PLAYNITE) && !pc.isClosing(DESKTOP_APP));
    EXPECT(pc.epoch.current() != before);
    EXPECT(pc.streamOf(TV) == tv && pc.streamOf(PHONE) == phone);
    EXPECT(pc.isAt(TV, Where::Self, Where::Other));
    EXPECT(pc.director.view(TV).app == STEAM);

    TEST("its exit is an exit like any other: every device reads appExited, the asker too");
    pc.last = pc.director.setApps(apps(false));
    EXPECT(!pc.isClosing(STEAM));
    EXPECT(pc.ended(tv, EndReason::AppExited) && pc.ended(phone, EndReason::AppExited));
    EXPECT(pc.endedAs(TV, EndReason::AppExited) && pc.endedAs(PHONE, EndReason::AppExited));
    EXPECT(!pc.director.view(TV).app);

    TEST("one that stays open transitions to stillRunning after 8 s, and can be asked or forced");
    Pc stays(true);
    stays.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    stays.close(PHONE, STEAM);
    EXPECT(stays.closeStateOf(STEAM) == AppCloseState::Closing);
    EXPECT_EQ(stays.director.nextDueUs().value_or(0), stays.nowUs + 8 * SECOND);
    stays.director.tick(stays.nowUs + 8 * SECOND - 1);
    EXPECT(stays.isClosing(STEAM) && stays.closeStateOf(STEAM) == AppCloseState::Closing);
    const uint32_t asked = stays.epoch.current();
    EXPECT(stays.director.tick(stays.nowUs + 8 * SECOND).empty());
    EXPECT(!stays.isClosing(STEAM) && stays.closeStateOf(STEAM) == AppCloseState::StillRunning);
    EXPECT(stays.epoch.current() != asked);
    EXPECT(stays.director.view(TV).apps[STEAM].running);
    EXPECT(stays.streamOf(TV) != 0 && stays.director.view(TV).app == STEAM);
    EXPECT(!stays.director.nextDueUs());
    stays.nowUs += 20 * SECOND;
    EXPECT(stays.close(PHONE, STEAM) == CloseResult::Ok);
    EXPECT(stays.effect(ScreenEffectKind::AskAppToClose) != nullptr && stays.isClosing(STEAM));
    EXPECT(stays.closeStateOf(STEAM) == AppCloseState::Closing);

    TEST("asking gracefully again while closing deduplicates; force=true escalates immediately");
    const uint32_t shown = stays.epoch.current();
    stays.nowUs += 4 * SECOND;
    stays.close(TV, STEAM);
    EXPECT(stays.last.empty());
    EXPECT_EQ(stays.epoch.current(), shown);
    stays.director.tick(stays.nowUs + 4 * SECOND - 1);
    EXPECT(stays.isClosing(STEAM));
    stays.director.tick(stays.nowUs + 4 * SECOND);
    EXPECT(!stays.isClosing(STEAM) && stays.closeStateOf(STEAM) == AppCloseState::StillRunning);

    TEST("force=true bypasses dedup during the 8 s window and emits AskAppToClose with force=true");
    stays.close(TV, STEAM);
    EXPECT(stays.isClosing(STEAM));
    stays.nowUs += 2 * SECOND;
    EXPECT(stays.close(TV, STEAM, true) == CloseResult::Ok);
    const ScreenEffect* forced = stays.effect(ScreenEffectKind::AskAppToClose);
    EXPECT(forced != nullptr && forced->app == STEAM && forced->force);
    EXPECT(stays.isClosing(STEAM) && stays.closeStateOf(STEAM) == AppCloseState::Closing);

    TEST("asked again at the very end, before anybody looked at the clock: it is asked again");
    stays.close(TV, STEAM);
    stays.nowUs += 8 * SECOND;
    stays.close(TV, STEAM);
    EXPECT(stays.effect(ScreenEffectKind::AskAppToClose) != nullptr);
    stays.director.tick(stays.nowUs + 8 * SECOND - 1);
    EXPECT(stays.isClosing(STEAM));

    TEST("an app that is not the current one can be closed, and any number at once");
    Pc other;
    other.director.setApps(apps(true, true));
    other.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t kept = other.streamOf(TV);
    EXPECT(other.close(PHONE, PLAYNITE) == CloseResult::Ok);
    asks = other.effect(ScreenEffectKind::AskAppToClose);
    EXPECT(asks != nullptr && asks->app == PLAYNITE);
    other.nowUs += 4 * SECOND;
    other.close(PHONE, STEAM);
    EXPECT(other.isClosing(PLAYNITE) && other.isClosing(STEAM));

    TEST("each has its own 8 s, and the exit of one that is not current ends no viewing");
    other.director.tick(other.nowUs + 4 * SECOND);
    EXPECT(!other.isClosing(PLAYNITE) &&
           other.closeStateOf(PLAYNITE) == AppCloseState::StillRunning);
    EXPECT(other.isClosing(STEAM) && other.closeStateOf(STEAM) == AppCloseState::Closing);
    other.close(PHONE, PLAYNITE);
    EXPECT(other.director.setApps(apps(true, false)).empty());
    EXPECT(!other.isClosing(PLAYNITE) && other.closeStateOf(PLAYNITE) == AppCloseState::None);
    EXPECT(other.isClosing(STEAM));
    EXPECT_EQ(other.streamOf(TV), kept);

    TEST("an app that does not run is not asked, and nothing changes");
    Pc idle;
    const uint32_t quiet = idle.epoch.current();
    EXPECT(idle.close(PHONE, STEAM) == CloseResult::Ok);
    EXPECT(idle.last.empty() && !idle.isClosing(STEAM));
    EXPECT_EQ(idle.epoch.current(), quiet);

    TEST("the desktop is refused, and so is an app that is not listed");
    idle.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t desktop = idle.epoch.current();
    EXPECT(idle.close(PHONE, DESKTOP_APP) == CloseResult::NotClosable);
    EXPECT(idle.close(PHONE, TERMINAL) == CloseResult::UnknownApp);
    EXPECT(idle.close(PHONE, static_cast<AppRef>(MAX_APPS)) == CloseResult::UnknownApp);
    EXPECT(idle.director.closeApp(PHONE, std::nullopt, idle.nowUs).result ==
           CloseResult::UnknownApp);
    EXPECT_EQ(idle.epoch.current(), desktop);
    EXPECT(idle.streamOf(TV) != 0);

    TEST("one still starting: no longer current, everything stops, and only the asker reads none");
    Pc early;
    early.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    early.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    const uint32_t picture = early.streamOf(TV);
    const uint32_t sound = early.streamOf(PHONE);
    EXPECT(early.close(PHONE, STEAM) == CloseResult::Ok);
    EXPECT(early.ended(picture, EndReason::Closed) && early.ended(sound, EndReason::Closed));
    EXPECT(early.endedAs(TV, EndReason::Closed));
    EXPECT(!early.director.view(PHONE).ended);
    EXPECT(!early.director.view(TV).app && !early.director.view(TV).appStarting);

    TEST("closing a starting app emits CancelAppStart without AskAppToClose");
    EXPECT(early.effect(ScreenEffectKind::AskAppToClose) == nullptr && !early.isClosing(STEAM));
    const ScreenEffect* cancelled = early.effect(ScreenEffectKind::CancelAppStart);
    EXPECT(cancelled != nullptr && cancelled->app == STEAM);
    EXPECT(early.director.setApps(apps(true)).empty());
    EXPECT(early.director.view(TV).apps[STEAM].running);
    EXPECT(!early.director.view(TV).app && !early.isClosing(STEAM));

    TEST("an app that is closing keeps its number until it has gone");
    Pc held;
    AppPresences list = apps(false);
    list[TERMINAL] = {true, true};
    held.director.setApps(list);
    held.close(PHONE, TERMINAL);
    EXPECT(held.director.names(TERMINAL));
    held.director.setApps(apps(false));
    EXPECT(!held.isClosing(TERMINAL) && !held.director.names(TERMINAL));
}

void testLostDeviceKeepsQuiet() {
    const auto phoneHasTheSound = [](Pc& pc) {
        pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
        pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
        EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
        EXPECT(pc.route() == SoundRouteKind::Device);
    };
    TEST("the device that has the sound is lost, however: nothing starts to play aloud");
    for (const EndReason reason :
         {EndReason::ViewerLost, EndReason::SessionClosed, EndReason::Shutdown}) {
        Pc pc(true);
        phoneHasTheSound(pc);
        const uint32_t tv = pc.streamOf(TV);
        const uint32_t phone = pc.streamOf(PHONE);
        pc.last = reason == EndReason::ViewerLost ? pc.director.streamFailed(phone, reason)
                                                  : pc.director.sessionEnded(PHONE, reason);
        EXPECT(pc.ended(phone, reason) && pc.endedAs(PHONE, reason, EndedWhat::Sound));
        EXPECT(pc.effect(ScreenEffectKind::SetSound) == nullptr);
        EXPECT_EQ(pc.streamOf(TV), tv);
        EXPECT(pc.isAt(TV, Where::Self, Where::None));
        EXPECT(pc.route() == SoundRouteKind::None);

        TEST("and one write of picture, from any client, starts it");
        pc.put(TABLET, play(STEAM, STAYS, SoundTarget::Picture));
        const ScreenEffect* on = pc.effect(ScreenEffectKind::SetSound);
        EXPECT(on != nullptr && on->stream == tv && on->sound);
        EXPECT(pc.isAt(TV, Where::Self, Where::Self));
        EXPECT(pc.route() == SoundRouteKind::Picture);
    }

    TEST("the operator removes it: the same");
    Pc removed(true);
    phoneHasTheSound(removed);
    removed.director.deviceRemoved(PHONE);
    EXPECT(removed.isAt(TV, Where::Self, Where::None));
    EXPECT(removed.route() == SoundRouteKind::None);
    EXPECT(removed.endedAs(PHONE, EndReason::SessionClosed, EndedWhat::Sound));

    TEST("it is lost with no picture anywhere: the next app played has its sound");
    Pc alone(true);
    alone.put(PHONE, play(STEAM, PictureTarget::None, SoundTarget::Self));
    EXPECT(alone.isAt(PHONE, Where::None, Where::Self));
    alone.director.sessionEnded(PHONE, EndReason::SessionClosed);
    EXPECT(alone.isAt(TV, Where::None, Where::None));
    EXPECT(alone.route() == SoundRouteKind::Picture);

    TEST("the device with the picture is lost: the sound stays on the other");
    Pc picture(true);
    phoneHasTheSound(picture);
    picture.director.sessionEnded(TV, EndReason::SessionClosed);
    EXPECT(picture.isAt(PHONE, Where::None, Where::Self));
    EXPECT(picture.route() == SoundRouteKind::Device);

    TEST("the picture stops while the sound is off: the next one has its sound");
    Pc off(true);
    off.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::None));
    EXPECT(off.route() == SoundRouteKind::None);
    off.director.streamFailed(off.streamOf(TV), EndReason::ViewerLost);
    EXPECT(off.route() == SoundRouteKind::Picture);

    TEST("everything stops while a device holds the sound: the route starts over");
    Pc all(true);
    phoneHasTheSound(all);
    all.director.stopEverywhere(EndReason::Stopped);
    EXPECT(all.route() == SoundRouteKind::Picture);
    EXPECT(all.endedAs(PHONE, EndReason::Stopped, EndedWhat::Sound));
    EXPECT(all.endedAs(TV, EndReason::Stopped, EndedWhat::Picture));
}

void testWhatEnded() {
    ScreenPut quiet = play(STEAM, STAYS, SoundTarget::None);
    quiet.viewer.reset();
    Pc pc(true);
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));

    TEST("ended: the sound a device held alone went to another one: takenOver, sound");
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    pc.put(TABLET, play(STEAM, STAYS, SoundTarget::Self));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver, EndedWhat::Sound));

    TEST("ended: or back to the device with the picture: the same");
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Picture));
    EXPECT(pc.endedAs(TABLET, EndReason::TakenOver, EndedWhat::Sound));

    TEST("ended: another device's write turned it off: stopped, sound");
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    pc.put(TABLET, quiet);
    EXPECT(pc.endedAs(PHONE, EndReason::Stopped, EndedWhat::Sound));

    TEST("ended: who stops the Cast picture it sent itself reads no ending");
    {
        Pc castPc(true);
        ScreenPut cast = play(STEAM, PictureTarget::Cast, SoundTarget::Picture);
        cast.cast = CAST;
        cast.viewer.reset();
        castPc.put(PHONE, cast);
        EXPECT(castPc.isAt(PHONE, Where::Cast, Where::Cast));
        ScreenPut stopPic;
        stopPic.video = PictureTarget::None;
        castPc.put(PHONE, stopPic);
        EXPECT(!castPc.director.view(PHONE).ended.has_value());
    }

    TEST("ended: a picture's ending is a picture's, with or without its sound");
    for (const SoundTarget audio : {SoundTarget::Picture, SoundTarget::None}) {
        pc.put(TV, play(STEAM, PictureTarget::Self, audio));
        pc.put(PHONE, play(STEAM, PictureTarget::Self, audio));
        EXPECT(pc.endedAs(TV, EndReason::TakenOver, EndedWhat::Picture));
    }

    TEST("ended: a device has one, the newest");
    pc.put(TV, play(STEAM, STAYS, SoundTarget::Self));
    pc.put(TABLET, play(STEAM, STAYS, SoundTarget::Self));
    EXPECT(pc.endedAs(TV, EndReason::TakenOver, EndedWhat::Sound));

    TEST("ended: one that loses the sound it held and the picture it sent reads the picture's");
    ScreenPut cast = play(STEAM, PictureTarget::Cast, SoundTarget::Self);
    cast.cast = CAST;
    pc.put(PHONE, cast);
    pc.director.stopEverywhere(EndReason::Stopped);
    EXPECT(pc.endedAs(PHONE, EndReason::Stopped, EndedWhat::Picture));

    TEST("ended: another device turns the picture off and takes its sound: stopped, picture");
    ScreenPut listen = only(PictureTarget::None, SoundTarget::Self);
    listen.viewer = viewerAt(5000);
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(PHONE, listen);
    EXPECT(pc.isAt(PHONE, Where::None, Where::Self));
    EXPECT(pc.endedAs(TV, EndReason::Stopped, EndedWhat::Picture));

    TEST("ended: or turns it off and keeps the sound it had: the same");
    pc.put(TV, play(STEAM, PictureTarget::Self, STAYS));
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
    pc.put(PHONE, stopWrite());
    EXPECT(pc.isAt(PHONE, Where::None, Where::Self));
    EXPECT(pc.endedAs(TV, EndReason::Stopped, EndedWhat::Picture));

    TEST("ended: the picture went to a third device while another has the sound: takenOver");
    pc.put(TV, play(STEAM, PictureTarget::Self, STAYS));
    pc.put(TABLET, play(STEAM, PictureTarget::Self, STAYS));
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
    EXPECT(pc.endedAs(TV, EndReason::TakenOver, EndedWhat::Picture));
}

void testAWriteSaysWhatChanged() {
    const auto nothingOfAnApp = [](const Pc& pc) {
        return pc.effect(ScreenEffectKind::StartApp) == nullptr &&
               pc.effect(ScreenEffectKind::BringAppForward) == nullptr;
    };
    TEST("a mute, a sound again and a stop start no app and bring none forward");
    Pc pc(true);
    pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t stream = pc.streamOf(PHONE);
    for (const bool named : {true, false}) {
        ScreenPut write = muteWrite();
        write.keep = named ? stream : 0;
        EXPECT(pc.put(PHONE, write) == PutResult::Ok);
        EXPECT(nothingOfAnApp(pc) && pc.isAt(PHONE, Where::Self, Where::None));
        write.audio = SoundTarget::Picture;
        pc.put(PHONE, write);
        EXPECT(nothingOfAnApp(pc) && pc.isAt(PHONE, Where::Self, Where::Self));
        EXPECT_EQ(pc.streamOf(PHONE), stream);
    }
    pc.put(PHONE, stopWrite());
    EXPECT(nothingOfAnApp(pc) && pc.isAt(PHONE, Where::None, Where::None));
    EXPECT(pc.director.view(PHONE).app == STEAM);

    TEST("the app exits before the person presses: nothing changes, and the state says why");
    for (const ScreenPut& write : {muteWrite(), stopWrite(), only(STAYS, SoundTarget::Picture)}) {
        Pc gone(true);
        gone.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
        gone.director.setApps(apps(false));
        const uint32_t before = gone.epoch.current();
        EXPECT(gone.put(PHONE, write) == PutResult::Ok);
        EXPECT(gone.last.empty());
        EXPECT_EQ(gone.epoch.current(), before);
        EXPECT(gone.endedAs(PHONE, EndReason::AppExited));
        EXPECT(!gone.director.view(PHONE).app);
    }

    TEST("nor can the picture or the sound be asked for with no app");
    Pc idle;
    const uint32_t quiet = idle.epoch.current();
    for (ScreenPut write : {only(PictureTarget::Self, STAYS), only(STAYS, SoundTarget::Self),
                            only(PictureTarget::Self, SoundTarget::Picture)}) {
        write.viewer = viewerAt(5000);
        EXPECT(idle.put(PHONE, write) == PutResult::Ok);
        EXPECT(idle.last.empty() && idle.isAt(PHONE, Where::None, Where::None));
    }
    EXPECT_EQ(idle.epoch.current(), quiet);

    TEST("a tile starts its app, and the picture and the sound stay where they are");
    Pc tile(true);
    tile.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    tile.put(TABLET, play(STEAM, STAYS, SoundTarget::Self));
    const uint32_t tv = tile.streamOf(TV);
    const uint32_t tablet = tile.streamOf(TABLET);
    ScreenPut playnite;
    playnite.app = PLAYNITE;
    for (const DeviceRef device : {PHONE, TV, TABLET}) {
        EXPECT(tile.put(device, playnite) == PutResult::Ok);
        EXPECT(tile.effect(ScreenEffectKind::MakeStream) == nullptr);
        EXPECT_EQ(tile.streamOf(TV), tv);
        EXPECT_EQ(tile.streamOf(TABLET), tablet);
        EXPECT(tile.isAt(TV, Where::Self, Where::Other));
    }
    EXPECT(tile.director.view(TV).app == PLAYNITE);

    TEST("the picture has just gone to a Cast device: a mute from the phone leaves it there");
    Pc moved(true);
    moved.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    moved.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    ScreenPut cast = only(PictureTarget::Cast, STAYS);
    cast.cast = CAST;
    moved.put(TV, cast);
    EXPECT(moved.isAt(PHONE, Where::Cast, Where::Self));
    moved.put(PHONE, muteWrite());
    EXPECT(moved.effect(ScreenEffectKind::StopCast) == nullptr);
    EXPECT(moved.isAt(TV, Where::Cast, Where::None));
    EXPECT(moved.route() == SoundRouteKind::None);

    TEST("a sound that is off stays off as the picture moves, and is back once it stopped");
    ScreenPut here = only(PictureTarget::Self, STAYS);
    here.viewer = viewerAt(5000);
    moved.put(TV, here);
    EXPECT(moved.isAt(TV, Where::Self, Where::None));
    EXPECT(moved.route() == SoundRouteKind::None);
    moved.put(PHONE, stopWrite());
    EXPECT(moved.route() == SoundRouteKind::Picture);

    TEST("the picture comes to the device that has the sound: the two are one thing again");
    moved.put(TV, here);
    moved.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    ScreenPut toPhone = here;
    toPhone.keep = moved.streamOf(PHONE);
    moved.put(PHONE, toPhone);
    EXPECT_EQ(moved.streamOf(PHONE), toPhone.keep);
    EXPECT(moved.isAt(PHONE, Where::Self, Where::Self));
    EXPECT(moved.route() == SoundRouteKind::Picture);

    TEST("a viewer without the stream it keeps replaces it, whatever else the write says");
    ScreenPut restarted = muteWrite();
    restarted.viewer = viewerAt(6000);
    moved.put(PHONE, restarted);
    EXPECT(moved.ended(toPhone.keep, EndReason::Restarted));
    EXPECT(moved.isAt(PHONE, Where::Self, Where::None));
}

void testOneShapeForLife() {
    HostScreen smaller = host1080();
    smaller.width = 1280;
    smaller.height = 720;
    const auto givesPictureAway = [](Pc& pc) {
        pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
        const uint32_t stream = pc.streamOf(PHONE);
        ScreenPut away = only(PictureTarget::Cast, SoundTarget::Self);
        away.cast = CAST;
        away.keep = stream;
        EXPECT(pc.put(PHONE, away) == PutResult::Ok);
        EXPECT_EQ(pc.streamOf(PHONE), stream);
        EXPECT(!pc.paramsOf(PHONE).video);
        return stream;
    };
    TEST("a stream that gives its picture away takes the same one back");
    Pc pc(true);
    ScreenPut back = only(PictureTarget::Self, STAYS);
    back.keep = givesPictureAway(pc);
    const VideoParams was = need(pickVideo(viewerAt(5000), host1080()));
    pc.put(PHONE, back);
    EXPECT_EQ(pc.streamOf(PHONE), back.keep);
    EXPECT(pc.paramsOf(PHONE).video == was);

    TEST("and is replaced when the picture has another shape by then, with or without a viewer");
    for (const bool named : {true, false}) {
        Pc other(true);
        ScreenPut write = only(PictureTarget::Self, STAYS);
        write.keep = givesPictureAway(other);
        if (named) write.viewer = viewerAt(5000);
        EXPECT(other.director.setHostScreen(smaller, 77).empty());
        EXPECT_EQ(other.streamOf(PHONE), write.keep);
        EXPECT(other.put(PHONE, write) == PutResult::Ok);
        EXPECT(other.ended(write.keep, EndReason::Restarted));
        EXPECT(other.streamOf(PHONE) != write.keep);
        EXPECT_EQ(need(other.paramsOf(PHONE).video).width, 1280U);
        EXPECT(other.isAt(PHONE, Where::Self, Where::Self));
        EXPECT(!other.director.view(PHONE).ended);
    }

    TEST("one made for the sound alone takes its shape with its first picture, and holds to it");
    Pc sound(true);
    sound.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    sound.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    sound.director.setHostScreen(smaller, 77);
    back.keep = sound.streamOf(PHONE);
    sound.put(PHONE, back);
    EXPECT_EQ(sound.streamOf(PHONE), back.keep);
    EXPECT_EQ(need(sound.paramsOf(PHONE).video).width, 1280U);
    ScreenPut away = only(PictureTarget::Cast, SoundTarget::Self);
    away.cast = CAST;
    away.keep = back.keep;
    sound.put(PHONE, away);
    sound.director.setHostScreen(host1080(), 78);
    sound.put(PHONE, back);
    EXPECT(sound.ended(back.keep, EndReason::Restarted));
}

void testSoundThatFails() {
    TEST("the PC's sound fails: the picture goes on, the sound is nowhere, the route stays");
    Pc pc(true);
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t tv = pc.streamOf(TV);
    const uint32_t before = pc.epoch.current();
    pc.last = pc.director.soundFailed();
    const ScreenEffect* off = pc.effect(ScreenEffectKind::SetSound);
    EXPECT(off != nullptr && off->stream == tv && !off->sound);
    EXPECT(pc.isAt(TV, Where::Self, Where::None));
    EXPECT(pc.route() == SoundRouteKind::Picture);
    EXPECT(pc.epoch.current() != before);
    EXPECT(pc.director.soundFailed().empty());

    TEST("the next write that asks for the sound tries again, on the stream there is");
    ScreenPut again = play(STEAM, PictureTarget::Self, SoundTarget::None);
    again.keep = tv;
    pc.put(TV, again);
    EXPECT(pc.isAt(TV, Where::Self, Where::None));
    again.audio = SoundTarget::Picture;
    pc.put(TV, again);
    EXPECT_EQ(pc.streamOf(TV), tv);
    EXPECT(pc.isAt(TV, Where::Self, Where::Self));

    TEST("a refused write tries nothing");
    pc.director.soundFailed();
    EXPECT(pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture, blindViewer())) ==
           PutResult::NothingPlayable);
    again.audio = STAYS; // which asks for nothing: the picture is there already
    pc.put(TV, again);
    EXPECT(pc.isAt(TV, Where::Self, Where::None));

    TEST("bringing the picture somewhere asks for the sound that goes with it");
    pc.put(PHONE, play(STEAM, PictureTarget::Self, STAYS));
    EXPECT(pc.isAt(PHONE, Where::Self, Where::Self));
    pc.put(TV, play(STEAM, PictureTarget::Self, STAYS));
    pc.director.soundFailed();

    TEST("a device that held the sound alone has nothing left: captureFailed, sound");
    pc.put(PHONE, play(STEAM, STAYS, SoundTarget::Self));
    const uint32_t phone = pc.streamOf(PHONE);
    pc.last = pc.director.soundFailed();
    EXPECT(pc.ended(phone, EndReason::CaptureFailed));
    EXPECT(pc.endedAs(PHONE, EndReason::CaptureFailed, EndedWhat::Sound));
    EXPECT(pc.isAt(TV, Where::Self, Where::None));

    TEST("a PC with no sound to give: its picture is silent, and its sound alone is nothing");
    Pc mute(true);
    EXPECT(mute.director.setHostSound(false).empty());
    mute.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(mute.isAt(TV, Where::Self, Where::None));
    EXPECT(mute.route() == SoundRouteKind::Picture);
    EXPECT(mute.put(PHONE, play(STEAM, STAYS, SoundTarget::Self)) == PutResult::NothingPlayable);
    ScreenPut cast = play(STEAM, PictureTarget::Cast, SoundTarget::Picture);
    cast.cast = CAST;
    mute.put(TV, cast);
    EXPECT(!mute.effect(ScreenEffectKind::StartCast)->sound);
    EXPECT(mute.isAt(TV, Where::Cast, Where::None));
}

void testEndingsLapse() {
    constexpr uint64_t MINUTE = 60 * SECOND;
    // As the service does: a tick after every event, and one when it is due.
    const auto tickAt = [](Pc& pc, uint64_t nowUs) {
        pc.nowUs = nowUs;
        EXPECT(pc.director.tick(nowUs).empty());
    };
    const auto endedBySwitch = [&tickAt](Pc& pc, DeviceRef device, uint64_t nowUs) {
        pc.nowUs = nowUs;
        pc.put(device, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
        pc.director.stopEverywhere(EndReason::DisabledByHost);
        tickAt(pc, nowUs);
    };

    TEST("an ending lapses after 10 minutes, and that moves the epoch");
    Pc pc(true);
    endedBySwitch(pc, TV, SECOND);
    EXPECT_EQ(need(pc.director.nextDueUs()), SECOND + 10 * MINUTE);
    const uint32_t before = pc.epoch.current();
    tickAt(pc, 10 * MINUTE);
    EXPECT(pc.endedAs(TV, EndReason::DisabledByHost));
    EXPECT_EQ(pc.epoch.current(), before);
    tickAt(pc, SECOND + 10 * MINUTE);
    EXPECT(!pc.director.view(TV).ended);
    EXPECT(pc.epoch.current() != before);
    EXPECT(!pc.director.nextDueUs());

    TEST("an ending no tick has seen yet is due at once, so its owner looks");
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.director.stopEverywhere(EndReason::DisabledByHost);
    EXPECT(need(pc.director.nextDueUs()) <= pc.nowUs);
    const uint32_t seen = pc.epoch.current();
    tickAt(pc, pc.nowUs);
    EXPECT_EQ(pc.epoch.current(), seen);
    EXPECT_EQ(need(pc.director.nextDueUs()), pc.nowUs + 10 * MINUTE);

    TEST("a newer ending is not dropped by the older one's timer");
    Pc twice(true);
    endedBySwitch(twice, TV, SECOND);
    endedBySwitch(twice, TV, 9 * MINUTE);
    tickAt(twice, SECOND + 10 * MINUTE);
    EXPECT(twice.endedAs(TV, EndReason::DisabledByHost));
    EXPECT_EQ(need(twice.director.nextDueUs()), 19 * MINUTE);
    tickAt(twice, 19 * MINUTE);
    EXPECT(!twice.director.view(TV).ended);

    TEST("each device's ending lapses in its own time");
    Pc two(true);
    endedBySwitch(two, TV, MINUTE);
    endedBySwitch(two, PHONE, 5 * MINUTE);
    EXPECT_EQ(need(two.director.nextDueUs()), 11 * MINUTE);
    tickAt(two, 11 * MINUTE);
    EXPECT(!two.director.view(TV).ended);
    EXPECT(two.endedAs(PHONE, EndReason::DisabledByHost));

    TEST("a device that views again and stops itself reads no ending when the old timer fires");
    Pc again(true);
    endedBySwitch(again, TV, SECOND);
    again.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    ScreenPut none = play(STEAM, PictureTarget::None, SoundTarget::None);
    none.viewer.reset();
    again.put(TV, none);
    EXPECT(!again.director.view(TV).ended);
    const uint32_t still = again.epoch.current();
    tickAt(again, SECOND + 10 * MINUTE);
    EXPECT(!again.director.view(TV).ended);
    EXPECT_EQ(again.epoch.current(), still);
}

void testCast() {
    TEST("the picture goes to a Cast device with its sound, and every client sees it named");
    Pc pc;
    ScreenPut cast = play(DESKTOP_APP, PictureTarget::Cast, SoundTarget::Picture);
    cast.cast = CAST;
    cast.viewer.reset();
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t own = pc.streamOf(PHONE);
    EXPECT(pc.put(PHONE, cast) == PutResult::Ok);
    EXPECT(pc.ended(own, EndReason::Stopped));
    EXPECT(!pc.director.view(PHONE).ended); // it sent the picture on itself
    EXPECT(pc.effect(ScreenEffectKind::StartCast)->sound);
    EXPECT(pc.isAt(TV, Where::Cast, Where::Cast));
    EXPECT_EQ(pc.director.view(TV).cast, CAST);

    TEST("the sound leaves the Cast device for the phone, and comes back");
    ScreenPut listen = cast;
    listen.audio = SoundTarget::Self;
    listen.viewer = viewerAt(9);
    pc.put(PHONE, listen);
    EXPECT(!pc.effect(ScreenEffectKind::SetCastSound)->sound);
    EXPECT(pc.isAt(PHONE, Where::Cast, Where::Self));
    pc.put(PHONE, cast);
    EXPECT(pc.effect(ScreenEffectKind::SetCastSound)->sound);

    TEST("a device takes the picture from it; one that fails stops everything on it");
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.effect(ScreenEffectKind::StopCast)->reason == EndReason::TakenOver);
    pc.put(PHONE, cast);
    EXPECT(pc.director.castFailed(CAST + 1, EndReason::CaptureFailed).empty());
    pc.last = pc.director.castFailed(CAST, EndReason::ViewerLost);
    EXPECT(pc.effect(ScreenEffectKind::StopCast) != nullptr);
    EXPECT(pc.isAt(PHONE, Where::None, Where::None));
}

ScreenPut castTo(CastRef device, SoundTarget audio = SoundTarget::Picture) {
    ScreenPut out = play(STEAM, PictureTarget::Cast, audio);
    out.cast = device;
    if (audio != SoundTarget::Self) out.viewer.reset();
    return out;
}

void testWhoseCastItIs() {
    TEST("a Cast picture that fails is the ending of the device that sent it, and no other's");
    for (const EndReason reason :
         {EndReason::ViewerFailed, EndReason::ViewerLost, EndReason::Stopped,
          EndReason::CaptureFailed, EndReason::EncoderFailed}) {
        Pc pc(true);
        pc.put(PHONE, castTo(CAST));
        pc.last = pc.director.castFailed(CAST, reason);
        const ScreenEffect* stop = pc.effect(ScreenEffectKind::StopCast);
        EXPECT(stop != nullptr && stop->reason == reason);
        EXPECT(pc.endedAs(PHONE, reason));
        const auto ended = pc.director.view(PHONE).ended;
        EXPECT(ended && ended->app == STEAM);
        EXPECT(!pc.director.view(TV).ended);
    }

    TEST("the app exits, the operator stops it, the switch: the sender reads each");
    Pc exits(true);
    exits.put(PHONE, castTo(CAST));
    exits.director.setApps(apps(false));
    EXPECT(exits.endedAs(PHONE, EndReason::AppExited));
    for (const EndReason reason : {EndReason::Stopped, EndReason::DisabledByHost}) {
        Pc pc(true);
        pc.put(PHONE, castTo(CAST));
        pc.director.stopEverywhere(reason);
        EXPECT(pc.endedAs(PHONE, reason));
    }

    TEST("the sender moves it, takes it back or stops it: nothing is recorded for it");
    ScreenPut none = play(STEAM, PictureTarget::None, SoundTarget::None);
    none.viewer.reset();
    Pc own(true);
    own.put(PHONE, castTo(CAST));
    own.put(PHONE, castTo(CAST + 1));
    EXPECT(own.effect(ScreenEffectKind::StartCast) != nullptr);
    EXPECT(!own.director.view(PHONE).ended);
    own.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(!own.director.view(PHONE).ended);
    own.put(PHONE, castTo(CAST));
    own.put(PHONE, none);
    EXPECT(own.effect(ScreenEffectKind::StopCast) != nullptr);
    EXPECT(!own.director.view(PHONE).ended);

    TEST("another device stops it: stopped. Takes it, or sends it elsewhere: takenOver");
    Pc others(true);
    others.put(PHONE, castTo(CAST));
    others.put(TV, none);
    EXPECT(others.endedAs(PHONE, EndReason::Stopped));
    // Also when that device takes the sound, from the TV or from the sender itself:
    // nobody has the picture.
    for (const SoundTarget heard : {SoundTarget::Picture, SoundTarget::Self}) {
        others.put(PHONE, castTo(CAST, heard));
        others.put(TV, play(STEAM, PictureTarget::None, SoundTarget::Self));
        EXPECT(others.isAt(TV, Where::None, Where::Self));
        EXPECT(others.endedAs(PHONE, EndReason::Stopped));
    }
    others.put(PHONE, castTo(CAST));
    EXPECT(!others.director.view(PHONE).ended); // it sends a picture again
    others.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(others.endedAs(PHONE, EndReason::TakenOver));
    others.put(PHONE, castTo(CAST));
    others.put(TABLET, castTo(CAST + 1));
    EXPECT(others.endedAs(PHONE, EndReason::TakenOver));

    TEST("and the picture is then the viewing of the device that sent it last");
    others.director.castFailed(CAST + 1, EndReason::ViewerFailed);
    EXPECT(others.endedAs(TABLET, EndReason::ViewerFailed));
    EXPECT(others.endedAs(PHONE, EndReason::TakenOver));

    TEST("a write that leaves the picture on its Cast device leaves it its sender's");
    Pc same(true);
    same.put(PHONE, castTo(CAST));
    same.put(TV, castTo(CAST, SoundTarget::Self));
    EXPECT(same.effect(ScreenEffectKind::StartCast) == nullptr);
    same.director.castFailed(CAST, EndReason::ViewerLost);
    EXPECT(same.endedAs(PHONE, EndReason::ViewerLost));
    EXPECT(!same.director.view(TV).ended);
    EXPECT(same.isAt(TV, Where::None, Where::Self));

    TEST("each device reads whether it sent the picture there; the operator sent none");
    const auto isOwn = [](const Pc& pc, DeviceRef device) {
        return pc.director.view(device).castIsOwn;
    };
    Pc sent(true);
    EXPECT(!isOwn(sent, PHONE));
    sent.put(PHONE, castTo(CAST));
    EXPECT(isOwn(sent, PHONE) && !isOwn(sent, TV) && !isOwn(sent, 0));

    TEST("another app or another sound there, from another device: it stays its sender's");
    ScreenPut tile = castTo(CAST);
    tile.app = DESKTOP_APP;
    EXPECT(sent.put(TV, tile) == PutResult::Ok);
    EXPECT(isOwn(sent, PHONE) && !isOwn(sent, TV));
    tile.audio = SoundTarget::None;
    EXPECT(sent.put(TV, tile) == PutResult::Ok);
    EXPECT(isOwn(sent, PHONE) && !isOwn(sent, TV));

    TEST("so it does when that device sends it there again, which changes nothing");
    const uint32_t shown = sent.epoch.current();
    EXPECT(sent.put(TV, tile) == PutResult::Ok);
    EXPECT(sent.last.empty()); // the TV itself is asked for nothing
    EXPECT_EQ(sent.epoch.current(), shown);
    EXPECT(isOwn(sent, PHONE) && !isOwn(sent, TV));

    TEST("and its end is its sender's too");
    EXPECT(sent.director.deviceRemoved(TV).empty());
    sent.director.castFailed(CAST, EndReason::ViewerLost);
    EXPECT(sent.endedAs(PHONE, EndReason::ViewerLost));
    EXPECT(!sent.director.view(TV).ended);
    EXPECT(!isOwn(sent, PHONE));

    TEST("the sender's session ends: the TV keeps playing, and it is still that device's");
    Pc leaves(true);
    leaves.put(PHONE, castTo(CAST));
    const uint32_t before = leaves.epoch.current();
    EXPECT(leaves.director.sessionEnded(PHONE, EndReason::SessionClosed).empty());
    EXPECT_EQ(leaves.epoch.current(), before);
    EXPECT(leaves.isAt(PHONE, Where::Cast, Where::Cast) && isOwn(leaves, PHONE));
    leaves.director.castFailed(CAST, EndReason::Stopped);
    EXPECT(leaves.endedAs(PHONE, EndReason::Stopped));

    TEST("the operator removes the sender: the picture on the TV stops, as stopped");
    Pc removed(true);
    removed.put(PHONE, castTo(CAST));
    EXPECT(removed.director.deviceRemoved(TV).empty());
    removed.last = removed.director.deviceRemoved(PHONE);
    const ScreenEffect* stop = removed.effect(ScreenEffectKind::StopCast);
    EXPECT(stop != nullptr && stop->reason == EndReason::Stopped);
    EXPECT(removed.isAt(TV, Where::None, Where::None));
    EXPECT(removed.endedAs(PHONE, EndReason::Stopped));

    TEST("also when it had the sound itself; another device keeps the sound it has");
    removed.put(PHONE, castTo(CAST, SoundTarget::Self));
    const uint32_t sound = removed.streamOf(PHONE);
    removed.last = removed.director.deviceRemoved(PHONE);
    EXPECT(removed.ended(sound, EndReason::SessionClosed));
    EXPECT(removed.effect(ScreenEffectKind::SetCastSound) == nullptr);
    EXPECT(removed.isAt(TV, Where::None, Where::None));
    EXPECT(removed.endedAs(PHONE, EndReason::Stopped));
    removed.put(PHONE, castTo(CAST));
    removed.put(TV, castTo(CAST, SoundTarget::Self));
    removed.director.deviceRemoved(PHONE);
    EXPECT(removed.isAt(TV, Where::None, Where::Self));

    TEST("a phone that has the sound of a Cast picture is lost: the TV stays silent");
    Pc back(true);
    back.put(PHONE, castTo(CAST, SoundTarget::Self));
    back.last = back.director.streamFailed(back.streamOf(PHONE), EndReason::ViewerLost);
    EXPECT(back.effect(ScreenEffectKind::SetCastSound) == nullptr);
    EXPECT(back.isAt(PHONE, Where::Cast, Where::None));
    EXPECT(back.endedAs(PHONE, EndReason::ViewerLost, EndedWhat::Sound));

    TEST("the TV fails while its sender has the sound: it hears on, and reads why the TV stopped");
    Pc hears(true);
    hears.put(PHONE, castTo(CAST, SoundTarget::Self));
    hears.director.castFailed(CAST, EndReason::ViewerFailed);
    EXPECT(hears.isAt(PHONE, Where::None, Where::Self));
    EXPECT(hears.endedAs(PHONE, EndReason::ViewerFailed, EndedWhat::Picture));
    EXPECT(hears.streamOf(PHONE) != 0);

    TEST("and once it stops that sound itself, it reads no ending");
    hears.put(PHONE, none);
    EXPECT(!hears.director.view(PHONE).ended);

    TEST("an app closed while it starts: the sender reads closed, unless it asked");
    for (const DeviceRef asker : {PHONE, TV}) {
        Pc early;
        early.put(PHONE, castTo(CAST));
        early.close(asker, STEAM);
        EXPECT(early.effect(ScreenEffectKind::StopCast) != nullptr);
        EXPECT_EQ(early.endedAs(PHONE, EndReason::Closed), asker == TV);
    }

    TEST("the sender's record lapses like any other");
    Pc lapses(true);
    lapses.put(PHONE, castTo(CAST));
    lapses.director.castFailed(CAST, EndReason::ViewerLost);
    lapses.director.tick(lapses.nowUs);
    EXPECT(lapses.endedAs(PHONE, EndReason::ViewerLost));
    lapses.director.tick(lapses.nowUs + 600 * SECOND);
    EXPECT(!lapses.director.view(PHONE).ended);
}

void testPlaces() {
    constexpr Place NOWHERE{};
    constexpr Place ON_TV{Place::Kind::Device, TV};
    constexpr Place ON_PHONE{Place::Kind::Device, PHONE};
    constexpr Place ON_CAST{Place::Kind::Cast, CAST};
    TEST("the PC's operator reads which device has the picture and which has the sound");
    Pc pc;
    EXPECT(pc.director.places() == ScreenPlaces{});
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.director.places() == (ScreenPlaces{ON_TV, ON_TV, 0}));
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::Self));
    EXPECT(pc.director.places() == (ScreenPlaces{ON_TV, ON_PHONE, 0}));
    pc.put(PHONE, play(DESKTOP_APP, STAYS, SoundTarget::None));
    EXPECT(pc.director.places() == (ScreenPlaces{ON_TV, NOWHERE, 0}));

    TEST("and of a picture on a Cast device, which device sent it there");
    ScreenPut cast = play(DESKTOP_APP, PictureTarget::Cast, SoundTarget::Picture);
    cast.cast = CAST;
    pc.put(TABLET, cast);
    EXPECT(pc.director.places() == (ScreenPlaces{ON_CAST, ON_CAST, TABLET}));
    pc.director.stopEverywhere(EndReason::Stopped);
    EXPECT(pc.director.places() == ScreenPlaces{});
}

void testHostChanges() {
    TEST("the PC's picture changes shape: a new stream follows the old, sound included");
    Pc pc;
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t id = pc.streamOf(TV);
    EXPECT(pc.director.setHostScreen(host1080(), 77).empty());
    HostScreen ultrawide = host1080();
    ultrawide.width = 2560;
    pc.last = pc.director.setHostScreen(ultrawide, 77);
    EXPECT(pc.ended(id, EndReason::Restarted));
    EXPECT_EQ(pc.streamOf(TV), 77U);
    EXPECT_EQ(need(pc.paramsOf(TV).video).width, 2560U);
    EXPECT_EQ(int{pc.paramsOf(TV).audioChannels}, 2);
    EXPECT(!pc.director.view(TV).ended);

    TEST("no encoder is left: encoderFailed");
    HostScreen none = ultrawide;
    none.encoderCount = 0;
    pc.last = pc.director.setHostScreen(none, 78);
    EXPECT(pc.ended(77, EndReason::EncoderFailed));
    EXPECT(pc.endedAs(TV, EndReason::EncoderFailed));
}

// What must hold after any sequence of events.
void testAnySequence() {
    TEST("any sequence: one place each, streams that match it, and the epoch tells of a change");
    satellite::test::SplitMix64 random{0xD13EC7};
    Pc pc;
    const DeviceRef devices[] = {PHONE, TV, TABLET};
    std::map<uint32_t, VideoParams> shapes; // by stream: one each, for its whole life
    const auto summary = [&](DeviceRef device) {
        const ScreenView v = pc.director.view(device);
        return std::tuple{v.app,
                          v.appStarting,
                          v.video,
                          v.audio,
                          v.soundRoute,
                          v.cast,
                          v.castIsOwn,
                          v.apps,
                          v.closing,
                          v.stream ? v.stream->id : 0U,
                          v.stream ? v.stream->params : StreamParams{},
                          v.ended ? v.ended->reason : EndReason::None,
                          v.ended ? v.ended->what : EndedWhat::Picture};
    };
    for (int step = 0; step < 30000; step++) {
        const uint32_t epoch = pc.epoch.current();
        const std::array before{summary(PHONE), summary(TV), summary(TABLET)};
        const DeviceRef device = devices[random() % 3];
        const Where soundBefore = pc.director.view(device).audio;
        const auto event = random() % 13;
        switch (event) {
        case 0:
        case 1:
        case 2:
        case 3: {
            ScreenPut write = play(static_cast<AppRef>(random() % 4), STAYS, STAYS);
            if (random() % 2 == 0) write.app.reset();
            if (random() % 2 == 0) write.video = static_cast<PictureTarget>(random() % 3);
            if (random() % 2 == 0) write.audio = static_cast<SoundTarget>(random() % 3);
            write.cast = static_cast<CastRef>(random() % 3);
            if (random() % 2 == 0) write.keep = pc.streamOf(device);
            if (random() % 2 == 0) write.viewer.reset();
            const ScreenView was = pc.director.view(device);
            const PutResult result = pc.put(device, write);
            const ScreenView is = pc.director.view(device);
            // A full list may have dropped one.
            EXPECT(pc.last.size() < 10);
            if (!write.app) {
                EXPECT(pc.effect(ScreenEffectKind::StartApp) == nullptr);
                EXPECT(pc.effect(ScreenEffectKind::BringAppForward) == nullptr);
                EXPECT(is.app == was.app || (!is.app && was.app == DESKTOP_APP));
            }
            if (result != PutResult::Ok || (!write.app && !was.app)) {
                EXPECT(pc.last.empty() && pc.epoch.current() == epoch);
            }
            if (!write.video) EXPECT(is.video == was.video && is.cast == was.cast);
            if (!write.audio && was.soundRoute == SoundRouteKind::Device) {
                EXPECT(is.audio == was.audio);
            }
            const bool asksForSelf =
                write.video == PictureTarget::Self || write.audio == SoundTarget::Self;
            if (!write.viewer && !asksForSelf) {
                EXPECT(pc.effect(ScreenEffectKind::MakeStream) == nullptr);
            }
            break;
        }
        case 4: {
            AppPresences list = apps(random() % 2 == 0, random() % 2 == 0);
            list[TERMINAL] = {random() % 3 != 0, random() % 2 == 0};
            pc.director.setApps(list);
            break;
        }
        case 5:
            pc.director.sessionEnded(device, EndReason::SessionClosed);
            break;
        case 6:
            pc.close(device, static_cast<AppRef>(random() % 4));
            break;
        case 7:
            pc.nowUs += random() % (random() % 2 == 0 ? 90 * SECOND : 5 * SECOND);
            pc.director.tick(pc.nowUs);
            break;
        case 8:
            pc.director.castFailed(static_cast<CastRef>(1 + random() % 2), EndReason::ViewerFailed);
            break;
        case 9: {
            const Where sound = pc.director.view(device).audio;
            pc.director.deviceRemoved(device);
            EXPECT_EQ(pc.streamOf(device), 0U);
            if (sound == Where::Other) EXPECT(pc.director.view(device).audio == Where::Other);
            break;
        }
        case 10:
            pc.director.soundFailed();
            break;
        case 11:
            pc.director.setHostSound(random() % 4 != 0);
            break;
        default: {
            HostScreen host = host1080();
            host.width = random() % 2 == 0 ? 1920 : 1280;
            pc.director.setHostScreen(host, pc.nextStream++);
            break;
        }
        }
        const ScreenView now = pc.director.view(device);
        // Only a write puts the sound somewhere.
        if (event > 3 && soundBefore == Where::None) EXPECT(now.audio == Where::None);
        switch (now.soundRoute) {
        case SoundRouteKind::Picture:
            EXPECT(now.audio == Where::None || now.audio == now.video);
            break;
        case SoundRouteKind::Device:
            EXPECT(now.audio == Where::Self || now.audio == Where::Other);
            EXPECT(now.audio != now.video || now.audio == Where::Other);
            break;
        case SoundRouteKind::None:
            EXPECT(now.audio == Where::None && now.video != Where::None);
            break;
        }
        int pictures = 0;
        int sounds = 0;
        int senders = 0;
        for (const DeviceRef d : devices) {
            const ScreenView v = pc.director.view(d);
            pictures += v.video == Where::Self ? 1 : 0;
            sounds += v.audio == Where::Self ? 1 : 0;
            senders += v.castIsOwn ? 1 : 0;
            EXPECT_EQ(v.stream.has_value(), v.video == Where::Self || v.audio == Where::Self);
            if (v.stream) {
                EXPECT_EQ(v.stream->params.video.has_value(), v.video == Where::Self);
                if (v.stream->params.video) {
                    const VideoParams& video = *v.stream->params.video;
                    EXPECT(shapes.try_emplace(v.stream->id, video).first->second == video);
                }
                EXPECT_EQ(v.stream->params.audioChannels != 0, v.audio == Where::Self);
                EXPECT(v.app.has_value());
                // A device that still hears the sound may read how its Cast picture ended.
                if (v.video == Where::Self) EXPECT(!v.ended);
            }
            if (v.audio == Where::Cast) EXPECT(v.video == Where::Cast);
            if (v.ended) EXPECT(v.ended->epoch != 0);
            EXPECT(!v.closing[DESKTOP_APP]);
            for (size_t app = 0; app < MAX_APPS; app++) {
                if (v.closing[app]) EXPECT(v.apps[app].running);
            }
        }
        EXPECT(pictures <= 1 && sounds <= 1);
        EXPECT_EQ(senders, now.video == Where::Cast ? 1 : 0);
        const std::array after{summary(PHONE), summary(TV), summary(TABLET)};
        if (before != after) EXPECT(pc.epoch.current() != epoch);
    }
}

} // namespace

void testD103QuickSettingsAndLiveReconfigure() {
    TEST("D-103 stream_params: applyQuickSettings supports HDR10/SDR/Auto, intentional virtual "
         "supersampling, and preserves 16:10 / 21:9 aspect ratios under matchClientMode");
    HostScreen vhost = host1080();
    vhost.width = 7680;
    vhost.height = 4320;
    vhost.refreshHz = 240;
    vhost.virtualRefreshHz = 240;
    vhost.displayMode = DisplayStrategy::VirtualCapture;
    vhost.matchClientMode = true;
    vhost.hdr10 = true;
    vhost.hdrMode = HdrMode::Auto;
    vhost.encoders[0] = {VideoCodec::H264, 4096, 4096, false, false};
    vhost.encoders[1] = {VideoCodec::Hevc, 8192, 8192, true, true};

    // 4K 240 Hz client on virtual host gets full 4K 240 Hz HDR10.
    ViewerDescriptor client4k = viewerAt(5000);
    client4k.video[0] = {VideoCodec::Hevc, 3840, 2160, 240, true, true};
    client4k.displayWidth = 3840;
    client4k.displayHeight = 2160;
    client4k.displayRefreshHz = 240;
    client4k.displayHdr10 = true;
    const VideoParams native4k = need(pickVideo(client4k, vhost));
    EXPECT_EQ(native4k.width, 3840U);
    EXPECT_EQ(native4k.height, 2160U);
    EXPECT_EQ(native4k.fps, 240U);
    EXPECT(native4k.hdr10);
    EXPECT_EQ(int{native4k.bitDepth}, 10);

    // 16:10 handheld (1280x800 @ 90 Hz) and 21:9 ultrawide (3440x1440 @ 165 Hz) are never clamped
    // into 16:9 buckets under virtual matchClientMode.
    ViewerDescriptor handheld = client4k;
    handheld.displayWidth = 1280;
    handheld.displayHeight = 800;
    handheld.displayRefreshHz = 90;
    const VideoParams deckVideo = need(pickVideo(handheld, vhost));
    EXPECT_EQ(deckVideo.width, 1280U);
    EXPECT_EQ(deckVideo.height, 800U);
    EXPECT_EQ(deckVideo.fps, 90U);

    ViewerDescriptor ultrawide = client4k;
    ultrawide.displayWidth = 3440;
    ultrawide.displayHeight = 1440;
    ultrawide.displayRefreshHz = 165;
    const VideoParams uwVideo = need(pickVideo(ultrawide, vhost));
    EXPECT_EQ(uwVideo.width, 3440U);
    EXPECT_EQ(uwVideo.height, 1440U);
    EXPECT_EQ(uwVideo.fps, 165U);

    // Intentional supersampling: 1080p client requesting 1440p virtual display target.
    ViewerDescriptor laptop1080 = client4k;
    laptop1080.displayWidth = 1920;
    laptop1080.displayHeight = 1080;
    laptop1080.displayRefreshHz = 60;
    laptop1080.video[0].hdr10 = false;
    QuickSettings qs;
    qs.targetWidth = 2560;
    qs.targetHeight = 1440;
    qs.hdr = HdrMode::Hdr10;
    const ViewerDescriptor supersampled = applyQuickSettings(laptop1080, qs, true);
    const VideoParams superVideo = need(pickVideo(supersampled, vhost));
    EXPECT_EQ(superVideo.width, 2560U);
    EXPECT_EQ(superVideo.height, 1440U);
    EXPECT(superVideo.hdr10);

    // Host owner SDR lock (M-5/D-12) still overrides client hdr=Hdr10 request.
    HostScreen hostSdrLocked = vhost;
    hostSdrLocked.hdrMode = HdrMode::Sdr;
    EXPECT(!need(pickVideo(supersampled, hostSdrLocked)).hdr10);

    // Zero one-way HDR10 latch: hdr=Sdr clears hdr10 and bitDepth -> 8; hdr=Auto restores base.
    QuickSettings sdrPatch;
    sdrPatch.hdr = HdrMode::Sdr;
    QuickSettings sdrQs = mergeQuickSettings(qs, sdrPatch);
    const VideoParams sdrVideo = need(pickVideo(applyQuickSettings(client4k, sdrQs, true), vhost));
    EXPECT(!sdrVideo.hdr10);
    EXPECT_EQ(int{sdrVideo.bitDepth}, 8);
    QuickSettings autoPatch;
    autoPatch.targetWidth = 0U;
    autoPatch.targetHeight = 0U;
    autoPatch.maxBitrateKbps = 0U;
    autoPatch.hdr = HdrMode::Auto;
    QuickSettings autoQs = mergeQuickSettings(sdrQs, autoPatch);
    EXPECT(!autoQs.targetWidth.has_value());
    EXPECT(!autoQs.targetHeight.has_value());
    EXPECT(!autoQs.maxBitrateKbps.has_value());
    EXPECT(!autoQs.hdr.has_value());
    const VideoParams restored = need(pickVideo(applyQuickSettings(client4k, autoQs, true), vhost));
    EXPECT(restored == native4k);

    TEST("D-103 Fast Path 1: BitrateController & FrameSchedule live cap + Auto reset + pacing + "
         "congestion ceiling");
    SendLimits limits;
    limits.bitrate = {16'666, 25'000'000, 2'000'000, 120'000'000};
    limits.initialUserCapBps = 15'000'000;
    limits.pacingMode = PacingMode::Balanced;
    FrameSchedule schedule(limits, 0, {});
    EXPECT_EQ(schedule.controller().capBps(), uint64_t{15'000'000});
    EXPECT_EQ(schedule.controller().bitsPerSecond(), uint64_t{15'000'000});
    // Live cap lower + LowestLatency tightens PathWait fullAboveUs.
    const uint64_t balancedFullUs = schedule.pathWait().fullAboveUs();
    schedule.setRateTuning(8'000'000, PacingMode::LowestLatency);
    EXPECT_EQ(schedule.controller().capBps(), uint64_t{8'000'000});
    EXPECT_EQ(schedule.controller().bitsPerSecond(), uint64_t{8'000'000});
    EXPECT(schedule.pathWait().fullAboveUs() < balancedFullUs);
    // Live Auto reset (0) restores original 120 Mbps default cap, Smooth widens cushion.
    schedule.setRateTuning(0ULL, PacingMode::Smooth);
    EXPECT_EQ(schedule.controller().capBps(), uint64_t{120'000'000});
    EXPECT(schedule.controller().bitsPerSecond() >= 25'000'000ULL);
    EXPECT(schedule.pathWait().fullAboveUs() > balancedFullUs);

    // Active congestion ceiling (from onPathOurs) caps BOTH manual setUserCapBps() increases
    // and Auto resets so neither jumps into a crowded radio.
    {
        BitrateController ctrl(limits.bitrate);
        ctrl.onPathCrowded(10'000'000ULL, 1'000'000ULL);
        ctrl.onPathOurs(10'000'000ULL, 1'200'000ULL); // ceilingBps_ = 8.5 Mbps, rate = 8.0 Mbps
        EXPECT(ctrl.bitsPerSecond() <= 8'500'000ULL);
        ctrl.setUserCapBps(20'000'000ULL);
        EXPECT(ctrl.bitsPerSecond() <= 8'500'000ULL);
        ctrl.setUserCapBps(0ULL);
        EXPECT(ctrl.bitsPerSecond() <= 8'500'000ULL);
    }

    TEST("D-103 ScreenDirector: Fast Path 1 rate tuning emits zero effects & preserves streamId");
    Pc pc(true);
    pc.director.setHostScreen(vhost, pc.nextStream++);
    EXPECT(pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture, client4k)) ==
           PutResult::Ok);
    const uint32_t streamId = pc.streamOf(PHONE);
    EXPECT_EQ(need(pc.paramsOf(PHONE).video).width, 3840U);
    EXPECT(need(pc.paramsOf(PHONE).video).hdr10);

    const uint32_t epochBeforeRate = pc.epoch.current();
    ScreenPut rateOnly;
    rateOnly.keep = streamId;
    QuickSettings rateOnlyQs;
    rateOnlyQs.maxBitrateKbps = 25'000U;
    rateOnlyQs.pacingMode = PacingMode::LowestLatency;
    rateOnly.quickSettings = rateOnlyQs;
    EXPECT(pc.put(PHONE, rateOnly) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), streamId);
    EXPECT(pc.last.empty());
    EXPECT_EQ(pc.epoch.current(), epochBeforeRate);
    EXPECT_EQ(need(pc.director.streamQuickSettings(streamId)).maxBitrateKbps.value_or(0U), 25'000U);

    // Clearing bitrate back to Auto via explicit 0.
    ScreenPut rateAuto;
    rateAuto.keep = streamId;
    QuickSettings rateAutoQs;
    rateAutoQs.maxBitrateKbps = 0U;
    rateAutoQs.pacingMode = PacingMode::Smooth;
    rateAuto.quickSettings = rateAutoQs;
    EXPECT(pc.put(PHONE, rateAuto) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), streamId);
    EXPECT(pc.last.empty());
    EXPECT(!need(pc.director.streamQuickSettings(streamId)).maxBitrateKbps.has_value());
    EXPECT(need(pc.director.streamQuickSettings(streamId)).pacingMode == PacingMode::Smooth);

    TEST("D-103 ScreenDirector: Fast Path 2 emits UpdatePicture on same streamId for res/FPS/HDR "
         "and restores immutable baseViewer on Auto");
    const uint32_t epochBeforeFast2 = pc.epoch.current();
    ScreenPut dropTo1080Sdr;
    dropTo1080Sdr.keep = streamId;
    QuickSettings dropQs;
    dropQs.maxWidth = 1920U;
    dropQs.maxHeight = 1080U;
    dropQs.maxFps = 60U;
    dropQs.hdr = HdrMode::Sdr;
    dropTo1080Sdr.quickSettings = dropQs;
    EXPECT(pc.put(PHONE, dropTo1080Sdr) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), streamId);
    EXPECT(pc.effect(ScreenEffectKind::EndStream) == nullptr);
    EXPECT(pc.effect(ScreenEffectKind::MakeStream) == nullptr);
    const ScreenEffect* updated = pc.effect(ScreenEffectKind::UpdatePicture);
    EXPECT(updated != nullptr && updated->stream == streamId);
    EXPECT(pc.epoch.current() != epochBeforeFast2);
    const VideoParams afterSdr = need(pc.paramsOf(PHONE).video);
    EXPECT_EQ(afterSdr.width, 1920U);
    EXPECT_EQ(afterSdr.height, 1080U);
    EXPECT_EQ(afterSdr.fps, 60U);
    EXPECT(!afterSdr.hdr10);
    EXPECT_EQ(int{afterSdr.bitDepth}, 8);

    // Reverting every knob back to Auto restores baseViewer's full 4K 240 Hz HDR10 on same id!
    ScreenPut backToAuto;
    backToAuto.keep = streamId;
    QuickSettings backToAutoQs;
    backToAutoQs.maxWidth = 0U;
    backToAutoQs.maxHeight = 0U;
    backToAutoQs.maxFps = 0U;
    backToAutoQs.hdr = HdrMode::Auto;
    backToAuto.quickSettings = backToAutoQs;
    EXPECT(pc.put(PHONE, backToAuto) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), streamId);
    EXPECT(pc.effect(ScreenEffectKind::UpdatePicture) != nullptr);
    const VideoParams restoredLive = need(pc.paramsOf(PHONE).video);
    EXPECT_EQ(restoredLive.width, 3840U);
    EXPECT_EQ(restoredLive.height, 2160U);
    EXPECT_EQ(restoredLive.fps, 240U);
    EXPECT(restoredLive.hdr10);
    EXPECT_EQ(int{restoredLive.bitDepth}, 10);

    TEST("D-103 ScreenDirector: Fast Path 3 codec switch uses UpdatePicture with liveCodecSwitch "
         "and clean Restarted without closing PC app for legacy viewers");
    // Legacy viewer (liveCodecSwitch == false): HEVC -> H.264 replaces stream without stopping app.
    ScreenPut toH264;
    toH264.keep = streamId;
    QuickSettings toH264Qs;
    toH264Qs.codec = CodecPreference::H264;
    toH264.quickSettings = toH264Qs;
    EXPECT(pc.put(PHONE, toH264) == PutResult::Ok);
    EXPECT(pc.ended(streamId, EndReason::Restarted));
    EXPECT(pc.effect(ScreenEffectKind::AskAppToClose) == nullptr);
    EXPECT(pc.streamOf(PHONE) != streamId);
    EXPECT(need(pc.paramsOf(PHONE).video).codec == VideoCodec::H264);

    // Protocol 7+ viewer with liveCodecSwitch == true: HEVC -> H.264 stays on same streamId!
    ViewerDescriptor modern = client4k;
    modern.liveCodecSwitch = true;
    EXPECT(pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture, modern)) ==
           PutResult::Ok);
    const uint32_t modernId = pc.streamOf(TV);
    EXPECT(need(pc.paramsOf(TV).video).codec == VideoCodec::Hevc);
    ScreenPut liveH264;
    liveH264.keep = modernId;
    QuickSettings liveH264Qs;
    liveH264Qs.codec = CodecPreference::H264;
    liveH264.quickSettings = liveH264Qs;
    EXPECT(pc.put(TV, liveH264) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(TV), modernId);
    EXPECT(pc.effect(ScreenEffectKind::UpdatePicture) != nullptr);
    EXPECT(pc.effect(ScreenEffectKind::EndStream) == nullptr);
    EXPECT(need(pc.paramsOf(TV).video).codec == VideoCodec::H264);
}

int main() {
    return satellite::test::runMain("test_screen_director", [] {
        testAppTable();
        testOpenList();
        testParams();
        testStart();
        testStartFails();
        testExit();
        testTakeOver();
        testSound();
        testKeep();
        testRefusals();
        testStops();
        testOwnEndings();
        testCloseAnApp();
        testLostDeviceKeepsQuiet();
        testWhatEnded();
        testAWriteSaysWhatChanged();
        testOneShapeForLife();
        testSoundThatFails();
        testEndingsLapse();
        testCast();
        testWhoseCastItIs();
        testPlaces();
        testHostChanges();
        testAnySequence();
        testD103QuickSettingsAndLiveReconfigure();
    });
}
