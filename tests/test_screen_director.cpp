// SPDX-License-Identifier: LGPL-3.0-or-later
// The rules of GET, PUT and DELETE /api/screen, with no server and no screen.
#include "screen_test_support.h"

#include "core/screen/app_table.h"
#include "core/screen/screen_director.h"
#include "test_util.h"

#include <algorithm>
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

ScreenPut play(AppRef app, PictureTarget video, SoundTarget audio,
               const ViewerDescriptor& viewer = viewerAt(5000)) {
    ScreenPut write;
    write.app = app;
    write.video = video;
    write.audio = audio;
    write.viewer = viewer;
    return write;
}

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
    pc.put(PHONE, play(STEAM, PictureTarget::Other, SoundTarget::Self));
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

    TEST("taking only the picture leaves the sound on the first, on its stream");
    const uint32_t before = pc.streamOf(PHONE);
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Other));
    EXPECT_EQ(pc.streamOf(PHONE), before);
    EXPECT(pc.effect(ScreenEffectKind::SetPicture) != nullptr);
    EXPECT(!pc.paramsOf(PHONE).video);
    EXPECT(pc.paramsOf(PHONE).audioChannels == 2);
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
}

void testSound() {
    TEST("a phone takes the sound of the picture on a TV, and hands it back");
    Pc pc;
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t tv = pc.streamOf(TV);
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Self));
    EXPECT_EQ(pc.streamOf(TV), tv);
    const ScreenEffect* off = pc.effect(ScreenEffectKind::SetSound);
    EXPECT(off != nullptr && off->stream == tv && !off->sound);
    const uint32_t phone = pc.streamOf(PHONE);
    EXPECT(!pc.paramsOf(PHONE).video);
    EXPECT(pc.isAt(PHONE, Where::Other, Where::Self));
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Picture));
    EXPECT(pc.ended(phone, EndReason::Stopped));
    const ScreenEffect* on = pc.effect(ScreenEffectKind::SetSound);
    EXPECT(on != nullptr && on->stream == tv && on->sound);
    EXPECT(pc.isAt(TV, Where::Self, Where::Self));

    TEST("a third device takes the sound: the second stops, the first keeps the picture");
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Self));
    const uint32_t second = pc.streamOf(PHONE);
    pc.put(TABLET, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Self));
    EXPECT(pc.ended(second, EndReason::TakenOver));
    EXPECT_EQ(pc.streamOf(TV), tv);

    TEST("other with no other device there settles as none");
    Pc alone;
    EXPECT(alone.put(PHONE, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Other)) ==
           PutResult::Ok);
    EXPECT(alone.isAt(PHONE, Where::None, Where::None));
    alone.put(PHONE, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t own = alone.streamOf(PHONE);
    alone.put(PHONE, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Other));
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

    TEST("keep: viewer is ignored");
    mute.viewer = blindViewer();
    mute.audio = SoundTarget::Picture;
    EXPECT(pc.put(PHONE, mute) == PutResult::Ok);
    EXPECT_EQ(pc.streamOf(PHONE), id);

    TEST("keep: an id that is not the caller's live stream makes a new one");
    ScreenPut stale = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    stale.keep = id + 500;
    pc.put(PHONE, stale);
    EXPECT(pc.streamOf(PHONE) != id);
    EXPECT(pc.ended(id, EndReason::Restarted));
    const uint32_t phones = pc.streamOf(PHONE);
    ScreenPut thief = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    thief.keep = phones;
    pc.put(TV, thief);
    EXPECT(pc.streamOf(TV) != phones);

    TEST("keep: a sound stream that gains the picture keeps its id");
    pc.put(PHONE, play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Self));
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
    write.app.reset();
    refused(write, PutResult::UnknownApp);
    refused(play(STEAM, PictureTarget::Self, SoundTarget::Picture), PutResult::UnknownApp);
    refused(play(DESKTOP_APP, PictureTarget::Cast, SoundTarget::Picture), PutResult::UnknownTarget);
    write = play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture);
    write.viewer.reset();
    refused(write, PutResult::ViewerNeeded);
    refused(play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture, blindViewer()),
            PutResult::NothingPlayable);
    refused(play(DESKTOP_APP, PictureTarget::Other, SoundTarget::Self, silentViewer()),
            PutResult::NothingPlayable);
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

    TEST("DELETE: the app is asked and stays current until it exits; every device stops");
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    const uint32_t id = pc.streamOf(TV);
    pc.last = pc.director.close(TABLET);
    EXPECT(pc.effect(ScreenEffectKind::AskAppToClose)->app == STEAM);
    EXPECT(pc.ended(id, EndReason::Closed));
    EXPECT(pc.director.view(TV).app == STEAM);
    EXPECT(!pc.director.view(TV).appStarting);
    pc.last = pc.director.setApps(apps(false));
    EXPECT(pc.last.empty());
    EXPECT(!pc.director.view(TV).app);
    EXPECT(pc.endedAs(TV, EndReason::Closed));

    TEST("DELETE with the desktop current only stops the picture");
    pc.put(TV, play(DESKTOP_APP, PictureTarget::Self, SoundTarget::Picture));
    pc.last = pc.director.close(TABLET);
    EXPECT(pc.effect(ScreenEffectKind::AskAppToClose) == nullptr);
    EXPECT(pc.endedAs(TV, EndReason::Closed));
    EXPECT(!pc.director.view(TV).app);

    TEST("DELETE with nothing on changes nothing");
    const uint32_t quiet = pc.epoch.current();
    EXPECT(pc.director.close(TABLET).empty());
    EXPECT_EQ(pc.epoch.current(), quiet);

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
    two.put(PHONE, play(STEAM, PictureTarget::Other, SoundTarget::Self));
    const uint32_t tv = two.streamOf(TV);
    const uint32_t phone = two.streamOf(PHONE);
    two.last = two.director.sessionEnded(PHONE, EndReason::SessionClosed);
    EXPECT(two.ended(phone, EndReason::SessionClosed));
    EXPECT_EQ(two.streamOf(TV), tv);
    EXPECT(two.isAt(TV, Where::Self, Where::None));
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

    TEST("a device that closes the app reads no ending; another that was viewing reads closed");
    Pc pc(true);
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(PHONE, play(STEAM, PictureTarget::Other, SoundTarget::Self));
    const uint32_t tv = pc.streamOf(TV);
    const uint32_t phone = pc.streamOf(PHONE);
    pc.last = pc.director.close(PHONE);
    EXPECT(pc.ended(tv, EndReason::Closed) && pc.ended(phone, EndReason::Closed));
    EXPECT(pc.endedAs(TV, EndReason::Closed));
    EXPECT(!pc.director.view(PHONE).ended);

    TEST("a device that leaves the sound where another has the picture reads no ending");
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(PHONE, play(STEAM, PictureTarget::Other, SoundTarget::Self));
    pc.put(PHONE, play(STEAM, PictureTarget::Other, SoundTarget::Picture));
    EXPECT_EQ(pc.streamOf(PHONE), 0U);
    EXPECT(!pc.director.view(PHONE).ended);

    TEST("an older ending survives the device stopping a picture that is elsewhere");
    pc.put(PHONE, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
    pc.put(PHONE, none);
    EXPECT(pc.endedAs(TV, EndReason::Stopped));
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
    pc.put(TV, play(STEAM, PictureTarget::Self, SoundTarget::Picture));
    pc.last = pc.director.close(PHONE);
    EXPECT(pc.endedAs(PHONE, EndReason::TakenOver));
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
    const auto summary = [&](DeviceRef device) {
        const ScreenView v = pc.director.view(device);
        return std::tuple{v.app,
                          v.appStarting,
                          v.video,
                          v.audio,
                          v.cast,
                          v.apps,
                          v.stream ? v.stream->id : 0U,
                          v.stream ? v.stream->params : StreamParams{},
                          v.ended ? v.ended->reason : EndReason::None};
    };
    for (int step = 0; step < 30000; step++) {
        const uint32_t epoch = pc.epoch.current();
        const std::array before{summary(PHONE), summary(TV), summary(TABLET)};
        const DeviceRef device = devices[random() % 3];
        switch (random() % 9) {
        case 0:
        case 1:
        case 2:
        case 3: {
            ScreenPut write =
                play(static_cast<AppRef>(random() % 4), static_cast<PictureTarget>(random() % 4),
                     static_cast<SoundTarget>(random() % 4));
            write.cast = static_cast<CastRef>(random() % 3);
            if (random() % 2 == 0) write.keep = pc.streamOf(device);
            if (random() % 5 == 0) write.viewer.reset();
            pc.put(device, write);
            // A full list may have dropped one.
            EXPECT(pc.last.size() < 10);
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
            pc.director.close(device);
            break;
        case 7:
            pc.nowUs += random() % (90 * SECOND);
            pc.director.tick(pc.nowUs);
            break;
        default: {
            HostScreen host = host1080();
            host.width = random() % 2 == 0 ? 1920 : 1280;
            pc.director.setHostScreen(host, pc.nextStream++);
            break;
        }
        }
        int pictures = 0;
        int sounds = 0;
        for (const DeviceRef d : devices) {
            const ScreenView v = pc.director.view(d);
            pictures += v.video == Where::Self ? 1 : 0;
            sounds += v.audio == Where::Self ? 1 : 0;
            EXPECT_EQ(v.stream.has_value(), v.video == Where::Self || v.audio == Where::Self);
            if (v.stream) {
                EXPECT_EQ(v.stream->params.video.has_value(), v.video == Where::Self);
                EXPECT_EQ(v.stream->params.audioChannels != 0, v.audio == Where::Self);
                EXPECT(v.app.has_value());
                EXPECT(!v.ended);
            }
            if (v.audio == Where::Cast) EXPECT(v.video == Where::Cast);
            if (v.ended) EXPECT(v.ended->epoch != 0);
        }
        EXPECT(pictures <= 1 && sounds <= 1);
        const std::array after{summary(PHONE), summary(TV), summary(TABLET)};
        if (before != after) EXPECT(pc.epoch.current() != epoch);
    }
}

} // namespace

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
        testEndingsLapse();
        testCast();
        testHostChanges();
        testAnySequence();
    });
}
