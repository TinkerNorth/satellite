// SPDX-License-Identifier: LGPL-3.0-or-later
// The screen from the outside: paired devices over HTTP and UDP, the operator over
// the admin routes, and everything between them real but the picture and the sound.
// Who may ask, what every answer says, and that each way a session ends reaches the
// viewer.
#include "app/app_state.h"
#include "core/hex.h"
#include "core/json.h"
#include "core/log_writer.h"
#include "net/pairing.h"
#include "net/pairing_service.h"
#include "net/routes_admin.h"
#include "net/routes_client.h"
#include "net/screen_json.h"
#include "net/session_crypto.h"
#include "config.h" // bare platform seam: resolved per-OS by the test target
#include "crypto.h"
#include "hermetic.h"
#include "loopback_server.h"
#include "screen_host_fixture.h"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <string_view>

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;
using satellite::Json;
using satellite::jsonBool;
using satellite::jsonInt;
using satellite::jsonObject;
using satellite::jsonParse;
using satellite::jsonStr;

namespace {

constexpr const char* JSON_TYPE = "application/json";

struct DiscardingLogSink : satellite::ILogSink {
    bool write(std::string_view) override { return true; }
    bool flush() override { return true; }
    bool rotateIfDue() override { return false; }
    void purge() override {}
};

struct Answer {
    int status = 0;
    std::string body;
    Json json;
    httplib::Headers headers;

    std::string header(const char* key) const {
        const auto it = headers.find(key);
        return it != headers.end() ? it->second : std::string();
    }
};

Answer read(const httplib::Result& result) {
    Answer out;
    EXPECT(static_cast<bool>(result));
    if (!result) return out;
    out.status = result->status;
    out.body = result->body;
    out.headers = result->headers;
    jsonParse(result->body, out.json);
    return out;
}

bool has(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

// A port nothing holds on any address, found the way the lane will take it. A port a
// loopback socket was handed says less: a system gives loopback a port that another
// program holds on the network's address, and the lane's bind of every address then fails
// for as long as that program lives.
uint16_t freePort() {
    UdpMediaSocket probe;
    std::string error;
    EXPECT_TELLING(probe.open(0, error), error);
    return probe.port();
}

std::atomic<int> permissionPagesOpened{0};

// Both route tables over one screen.
struct Pc {
    ScreenHostFixture host{
        {[] { return g_configStore->allowScreen(); },
         [] { return static_cast<uint16_t>(g_configStore->current()->screenPort); }}};
    PinRotation pins;
    satellite::test::LoopbackServer client;
    satellite::test::LoopbackServer admin;

    explicit Pc(bool allowed = true) {
        g_configStore->update([allowed](Config& cfg) {
            cfg.pairedDevices.clear();
            cfg.allowScreen = allowed;
            cfg.screenPort = freePort();
            return true;
        });
        RouteServices services{host.sessions, pins};
        services.screen = &host.screen;
        services.openScreenPermission = [] { permissionPagesOpened++; };
        registerClientRoutes(client.server, services);
        registerAdminRoutes(admin.server, services, nullptr);
        host.screen.start();
        EXPECT(client.start() && admin.start());
    }

    Answer adminGet(const char* path) { return read(slow(admin).Get(path)); }
    Answer adminPost(const std::string& path, const std::string& body = "{}") {
        return read(slow(admin).Post(path, body, JSON_TYPE));
    }
    Answer adminDelete(const std::string& path) { return read(slow(admin).Delete(path)); }

  private:
    static httplib::Client slow(const satellite::test::LoopbackServer& server) {
        httplib::Client out = server.client();
        out.set_read_timeout(15);
        return out;
    }
};

struct Phone {
    Pc& pc;
    std::string id;
    std::string name;
    CryptoKey key{};
    std::string connection;
    TestSocket socket;
    std::unique_ptr<LossyRelay> relay;
    std::unique_ptr<LaneViewer> viewer;
    uint32_t stream = 0;
    ViewerSalt salt{};

    Phone(Pc& p, const std::string& deviceId) : pc(p), id(deviceId), name("Phone of " + deviceId) {
        randombytes_buf(salt.data(), salt.size());
        pair();
        connect();
    }
    ~Phone() { viewer.reset(); }
    Phone(const Phone&) = delete;
    Phone& operator=(const Phone&) = delete;

    void pair() {
        randombytes_buf(key.data(), key.size());
        upsertPairedDevice(id, name, "127.0.0.1", hexEncode(key.data(), key.size()));
    }
    httplib::Headers auth(const char* language = "en") const {
        return {{"X-Device-Id", id},
                {"X-Hmac-Proof", computeHmacProof(key.data(), id)},
                {"Accept-Language", language}};
    }
    Json connect() {
        const Answer answer = read(pc.client.client().Put("/api/connections", auth(),
                                                          std::string(R"({"protocolVersion":)") +
                                                              std::to_string(PROTOCOL_VERSION) +
                                                              R"(,"hostFeatures":{"screen":true}})",
                                                          JSON_TYPE));
        connection = jsonStr(answer.json, "connectionId");
        return jsonObject(jsonObject(answer.json, "hostFeatures"), "screen");
    }

    Answer get(const char* path = "/api/screen", const char* language = "en") const {
        return read(pc.client.client().Get(path, auth(language)));
    }
    Answer getWith(const char* path, const httplib::Headers& extra,
                   const char* language = "en") const {
        httplib::Headers hdrs = auth(language);
        for (const auto& [k, v] : extra) hdrs.emplace(k, v);
        return read(pc.client.client().Get(path, hdrs));
    }
    Answer write(const std::string& body) const {
        return read(pc.client.client().Post("/api/screen", auth(), body, JSON_TYPE));
    }
    Answer close(const std::string& app, const std::string& query = {}) const {
        return read(pc.client.client().Delete("/api/screen/apps/" + app + query, auth()));
    }
    Answer setOverlay(const std::string& body) const {
        return read(pc.client.client().Post("/api/screen/overlay", auth(), body, JSON_TYPE));
    }
    Answer stop() { return ask(R"({"video":"none"})"); }

    std::string body(const char* video = "self", const char* audio = "picture") {
        if (!relay) {
            EXPECT(waitUntil([this] { return pc.host.socket.port() != 0; }));
            relay = std::make_unique<LossyRelay>(pc.host.socket.port());
            relay->setViewerPort(socket.port());
        }
        std::string out = R"({"app":"desktop",)";
        if (video != nullptr) out += R"("video":")" + std::string(video) + R"(",)";
        if (audio != nullptr) out += R"("audio":")" + std::string(audio) + R"(",)";
        if (stream != 0) out += R"("keep":)" + std::to_string(stream) + ",";
        return out + R"("viewer":{"port":)" + std::to_string(relay->hostSide()) + R"(,"salt":")" +
               hexEncode(salt.data(), salt.size()) + R"(")" +
               R"(,"video":[{"codec":"av1","profiles":["main"],"maxFps":"any"},)"
               R"({"codec":"h264","maxWidth":1280,"maxHeight":720,"maxFps":60}],)"
               R"("display":{"width":1920,"height":1080,"refreshHz":120},)"
               R"("audio":{"codecs":["opus"],"maxChannels":2},)"
               R"("aead":["chacha20poly1305"],"link":"ethernet"}})";
    }
    Answer ask(const std::string& what) {
        const Answer answer = write(what);
        if (answer.status == 200) follow(answer.json);
        return answer;
    }
    void follow(const Json& state) {
        const Json offered = jsonObject(state, "stream");
        uint64_t streamId = 0;
        satellite::jsonTryU64(offered, "id", streamId);
        if (streamId == stream) return;
        stream = static_cast<uint32_t>(streamId);
        if (stream == 0) return; // the last viewer stays, to hear why
        StreamOffer offer;
        offer.id = stream;
        offer.pairingKey = key;
        EXPECT(hexDecode(jsonStr(offered, "salt"), offer.salt.data(), offer.salt.size()));
        offer.viewerSalt = salt;
        const ViewerTag tag = viewerTag(salt);
        EXPECT_EQ(jsonStr(offered, "viewerTag"), hexEncode(tag.data(), tag.size()));
        offer.reportEveryFrames = static_cast<uint32_t>(jsonInt(offered, "reportEveryFrames"));
        viewer.reset();
        viewer = std::make_unique<LaneViewer>(offer, socket, relay->viewerSide(), syntheticFrame);
    }
    bool sees() {
        return viewer && waitUntil([&] { return viewer->frames >= 5; });
    }
    // Connects if it must, and plays.
    bool shows() {
        connect();
        stream = 0;
        return ask(body()).status == 200 && sees();
    }
    bool wasTold(EndReason reason) {
        return viewer && waitUntil([&] { return viewer->ends > 0; }) &&
               viewer->endReason == static_cast<uint32_t>(reason);
    }
};

void testWhoMayAsk() {
    TEST("no proof: 401, and a stranger learns nothing about the screen");
    Pc pc(false);
    Phone phone(pc, "a");
    httplib::Client cli = pc.client.client();
    for (const char* path : {"/api/screen", "/api/screen/targets"}) {
        EXPECT_EQ(read(cli.Get(path)).status, 401);
    }
    EXPECT_EQ(read(cli.Post("/api/screen", "{}", JSON_TYPE)).status, 401);
    EXPECT_EQ(read(cli.Delete("/api/screen/apps/desktop")).status, 401);

    TEST("switched off, or with no session: 403 SCREEN_NOT_GRANTED from every screen route");
    const auto refused = [](const Answer& answer) {
        EXPECT_EQ(answer.status, 403);
        EXPECT_EQ(jsonStr(answer.json, "error"), std::string("forbidden"));
        EXPECT_EQ(jsonStr(answer.json, "code"), std::string("SCREEN_NOT_GRANTED"));
    };
    const auto allRefused = [&] {
        refused(phone.get());
        refused(phone.get("/api/screen/targets"));
        refused(phone.write(R"({"app":"desktop"})"));
        refused(phone.close("desktop"));
    };
    allRefused();
    EXPECT_EQ(pc.host.socket.port(), uint16_t{0});
    const auto holdsIt = [&pc] {
        return has(pc.adminGet("/api/connections").body, R"("screenGranted":true)");
    };
    EXPECT(!holdsIt());

    TEST("the operator switches it on: the same session may ask");
    EXPECT_EQ(pc.adminPost("/api/config", R"({"allowScreen":true})").status, 200);
    EXPECT(waitUntil([&] { return phone.get().status == 200; }));
    EXPECT(holdsIt());
    EXPECT_EQ(pc.host.epoch.current(), jsonInt(phone.get().json, "epoch"));
    pc.host.sessions.closeSessionsForDevice("a", CLOSE_REASON_KICKED);
    allRefused();
}

void testOffAndOnAgain() {
    TEST("switched off and on again: the session has its grant, and the state still says why");
    Pc pc;
    Phone phone(pc, "a");
    EXPECT(phone.shows());
    EXPECT_EQ(pc.adminPost("/api/config", R"({"allowScreen":false})").status, 200);
    EXPECT(phone.wasTold(EndReason::DisabledByHost));
    EXPECT_EQ(phone.get().status, 403);
    EXPECT_EQ(pc.adminPost("/api/config", R"({"allowScreen":true})").status, 200);
    EXPECT(waitUntil([&] { return phone.get().status == 200; }));
    const std::string path = "/api/connections/" + phone.connection;
    const Json session = phone.get(path.c_str()).json;
    EXPECT(jsonBool(jsonObject(jsonObject(session, "hostFeatures"), "screen"), "granted"));
    EXPECT(has(phone.get().body, R"("ended":{"reason":"disabledByHost","what":"picture")"));
}

void testTheDocument() {
    TEST("the state with nothing on: the desktop, by its name in the reader's language");
    Pc pc;
    Phone phone(pc, "a");
    const std::string idle = phone.get().body;
    EXPECT(has(idle, R"("apps":[{"id":"desktop","kind":"desktop","name":"Desktop","running":true,)"
                     R"("source":"system","category":"desktop","steamAppId":null,)"
                     R"("hasArt":false,"artEtag":null,)"
                     R"("art":{"cover":{"available":false,"etag":null,"aspect":null},)"
                     R"("hero":{"available":false,"etag":null,"aspect":null},)"
                     R"("logo":{"available":false,"etag":null,"aspect":null},)"
                     R"("icon":{"available":false,"etag":null,"aspect":null}},)"
                     R"("closable":false,)"
                     R"("sessionModeHint":"desktop"}])"));
    EXPECT(has(idle, R"("sessionMode":"desktop")"));
    EXPECT(has(idle, R"("onGameExit":"stop")"));
    EXPECT(has(idle, R"("app":null,"video":{"on":"none"},)"
                     R"("audio":{"on":"none","route":"picture"},"ended":null)"));
    const std::map<std::string, std::string> names = {{"bs", "Radna površina"},
                                                      {"de", "Desktop"},
                                                      {"es", "Escritorio"},
                                                      {"fr", "Bureau"},
                                                      {"pt-BR", "Área de trabalho"}};
    for (const auto& [language, name] : names) {
        EXPECT(has(phone.get("/api/screen", language.c_str()).body, "\"name\":\"" + name + "\""));
    }

    TEST("playing: the answer is the state, with a stream the viewer opens as offered");
    const Answer playing = phone.ask(phone.body());
    EXPECT_EQ(playing.status, 200);
    EXPECT(has(playing.body, R"("app":{"id":"desktop","state":"running"})"));
    EXPECT(has(playing.body, R"("video":{"on":"self"},"audio":{"on":"self","route":"picture"})"));
    EXPECT(has(playing.body,
               R"("aead":"chacha20poly1305",)"
               R"("video":{"codec":"h264","chroma":"420","width":1280,"height":720,"fps":60,)"
               R"("hdr":"sdr","bitDepth":8,"colorSpace":"bt709",)"
               R"("displayMode":"physical_mirror","virtualRefreshHz":60,)"
               R"("cursorChannel":false,"fecMode":"gf8"},)"
               R"("audio":{"codec":"opus","channels":2,"channelLayout":"2.0",)"
               R"("sampleRate":48000,)"
               R"("frameUs":5000,"bitrateKbps":128,"soundStrategy":"loopback_shared",)"
               R"("capturedChannels":2,"recovering":false,"soundStrategyLocked":false},)"
               R"("reportEveryFrames":1,"maxFrameBytes":4194304,)"
               R"("captureStrategy":"mirror","telemetry":{)"));
    const Json stream = jsonObject(playing.json, "stream");
    EXPECT_EQ(jsonInt(stream, "port"), static_cast<long>(pc.host.socket.port()));
    EXPECT_EQ(jsonStr(stream, "salt").size(), size_t{32});
    EXPECT(phone.sees());
    EXPECT_EQ(phone.viewer->wrongFrames.load(), 0U);

    TEST("the operator stops it: this one reads adminStopped, the app and the epoch it showed");
    EXPECT_EQ(pc.adminPost("/api/screen/stop").status, 200);
    const Answer after = phone.get();
    EXPECT(!after.json.contains("stream"));
    const Json ended = jsonObject(after.json, "ended");
    EXPECT_EQ(jsonStr(ended, "reason"), std::string("adminStopped"));
    EXPECT_EQ(jsonStr(ended, "what"), std::string("picture"));
    EXPECT_EQ(jsonStr(ended, "app"), std::string("desktop"));
    EXPECT_EQ(jsonInt(ended, "epoch"), jsonInt(after.json, "epoch"));

    TEST("a write that stops this device's own picture: END says stopped, the state no ending");
    EXPECT(phone.shows());
    const Answer stopped = phone.stop();
    EXPECT(has(stopped.body, R"("ended":null)"));
    EXPECT(phone.wasTold(EndReason::Stopped));

    TEST("GET /api/screen/library: returns ETag-cached library and 404 for missing art");
    const Answer lib = phone.get("/api/screen/library");
    EXPECT_EQ(lib.status, 200);
    EXPECT(lib.json.contains("epoch"));
    EXPECT(lib.json.contains("apps") && lib.json["apps"].is_array());
    const Answer noArt = phone.get("/api/screen/apps/desktop/art");
    EXPECT_EQ(noArt.status, 404);
    const Answer noArtAlias = phone.get("/api/screen/apps/desktop/artwork");
    EXPECT_EQ(noArtAlias.status, 404);

    TEST("no Cast device is found, and none is searched for");
    EXPECT_EQ(phone.get("/api/screen/targets").body,
              std::string(R"({"searching":false,"targets":[]})"));
}

void testCastDevices() {
    TEST("the Cast devices a device may choose from, by an id and a name");
    Pc pc;
    Phone phone(pc, "a");
    Phone tablet(pc, "b");
    // Whoever asks from this PC is offered every one. An asker whose address the route lost
    // would be at NOWHERE, and so not be offered the one that is there.
    constexpr uint32_t NOWHERE = 0;
    pc.host.cast.set({{4, "cast:4", "Canary TV", "Chromecast"},
                      {5, "cast:5", "Other TV", "Google TV", {NOWHERE}}});
    pc.host.apps.set({{"dev:editor", "dev", "Editor", true}});
    const std::string listed =
        R"({"searching":true,"targets":[{"id":"cast:4","kind":"cast",)"
        R"("name":"Canary TV","model":"Chromecast","capabilityTier":"cast-os"},{"id":"cast:5",)"
        R"("kind":"cast","name":"Other TV","model":"Google TV","capabilityTier":"android-tv"}]})";
    EXPECT(waitUntil([&] { return phone.get("/api/screen/targets").body == listed; }));
    EXPECT(waitUntil([&] { return has(phone.get().body, "dev:editor"); }));

    TEST("a picture is sent to one: every device reads which, and only its sender that it sent it");
    const std::string onTv = R"({"on":"cast","target":"cast:4","name":"Canary TV",)";
    const std::string sound = R"(,"audio":)" + onTv + R"("route":"picture"},)";
    const std::string bySelf = R"("video":)" + onTv + R"("sentBy":"self"})" + sound;
    const std::string byOther = R"("video":)" + onTv + R"("sentBy":"other"})" + sound;
    const std::string showOnTv = R"({"app":"desktop","video":"cast:4"})";
    const Answer sent = phone.write(showOnTv);
    EXPECT_TELLING(sent.status == 200 && has(sent.body, bySelf), sent.body);
    EXPECT(!sent.json.contains("stream"));
    EXPECT(has(tablet.get().body, byOther));

    TEST("the other device picks another app there: the picture is still not its own");
    EXPECT(has(tablet.write(R"({"app":"dev:editor"})").body, byOther));
    EXPECT(has(phone.get().body, bySelf));

    TEST("nor is it when it sends the picture where it is already");
    EXPECT(has(tablet.write(R"({"video":"cast:4"})").body, byOther));
    EXPECT(has(phone.get().body, bySelf));

    TEST("one that cannot prove itself: its sender reads viewerFailed, and nobody else does");
    pc.host.cast.fail(4, EndReason::ViewerFailed, satellite::cast::CastTrouble::NotProven);
    EXPECT(has(phone.get().body, R"("ended":{"reason":"viewerFailed","what":"picture",)"));
    EXPECT(has(tablet.get().body, R"("video":{"on":"none"},)"));
    EXPECT(has(tablet.get().body, R"("ended":null)"));

    TEST("one that is not seen any more is no target: 404");
    pc.host.cast.set({});
    EXPECT(waitUntil([&] { return !has(phone.get("/api/screen/targets").body, "cast:4"); }));
    const Answer gone = phone.write(showOnTv);
    EXPECT_EQ(gone.status, 404);
    EXPECT_EQ(gone.body, std::string(R"({"error":"unknownTarget"})"));
}

void testCastForTheOperator() {
    TEST("the operator reads which TV shows the picture, and what is known of it there");
    Pc pc;
    const Phone phone(pc, "a");
    const auto operatorReads = [&pc](const std::string& part) {
        const auto reads = [&] { return has(pc.adminGet("/api/screen").body, part); };
        EXPECT_TELLING(waitUntil(reads), part << " in " << pc.adminGet("/api/screen").body);
    };
    pc.host.cast.set({{4, "cast:4", "Canary TV", "Chromecast"}});
    EXPECT(waitUntil([&] { return has(phone.get("/api/screen/targets").body, "cast:4"); }));
    operatorReads(R"("cast":null,"castEnded":null,"castBlocked":false,"castDevices":[{"id":)");
    EXPECT_EQ(phone.write(R"({"app":"desktop","video":"cast:4"})").status, 200);
    const std::string tv = R"("cast":{"id":"cast:4","kind":"cast","name":"Canary TV",)"
                           R"("model":"Chromecast","state":)";
    operatorReads(tv + R"("starting","figures":{}},)");
    CastPicture picture;
    picture.standing = satellite::cast::CastStanding::Showing;
    picture.display = {3840, 2160};
    pc.host.cast.show(picture);
    operatorReads(tv + R"("showing","display":{"width":3840,"height":2160},"figures":{}},)");

    TEST("a figure is there when the receiver has given it, and only then");
    picture.standing = satellite::cast::CastStanding::Stalled;
    picture.display.reset();
    picture.figures.framesPerSecond = 59.5;
    picture.figures.framesDropped = 0;
    pc.host.cast.show(picture);
    operatorReads(tv + R"("stalled","figures":{"framesPerSecond":59.5,"framesDropped":0}},)");
    picture.figures = {30.0, 4.25, 12.5, 8.0, 7, 1920, 1080, "canary/codec", std::nullopt};
    pc.host.cast.show(picture);
    const std::string numbers = R"("framesPerSecond":30.0,"decodeMs":4.25,"bufferMs":12.5,)"
                                R"("roundTripMs":8.0,"framesDropped":7,"width":1920,)"
                                R"("height":1080)";
    operatorReads(R"("figures":{)" + numbers + R"(,"codec":"canary/codec"}})");

    TEST("the numbers go into the diagnostics file, and no name does");
    EXPECT(has(pc.adminGet("/api/debug").body,
               R"("cast":{"state":"stalled","figures":{)" + numbers + "}}"));

    TEST("a picture there that ended by itself: the operator reads on which, and why by a code");
    pc.host.cast.fail(4, EndReason::ViewerFailed, satellite::cast::CastTrouble::NotProven);
    operatorReads(R"("cast":null,"castEnded":{"name":"Canary TV","reason":"viewerFailed",)"
                  R"("cause":"notProven","detail":"it is a test"},)");
    EXPECT(has(pc.adminGet("/api/debug").body,
               R"("castEnded":{"reason":"viewerFailed","cause":"notProven"})"));
    for (const char* path : {"/api/debug", "/api/diagnostics", "/api/logs"}) {
        EXPECT_TELLING(!has(pc.adminGet(path).body, "anary"), path);
    }

    TEST("a PC that cannot ask the network for them");
    pc.host.cast.blocked = true;
    pc.host.cast.set({});
    operatorReads(R"("castBlocked":true,"castDevices":[])");
    EXPECT(waitUntil([&] {
        return phone.get("/api/screen/targets").body == R"({"searching":false,"targets":[]})";
    }));
}

void testClosingAnApp() {
    TEST("DELETE of an app: 200, its entry says it is closing, and the picture stays");
    Pc pc;
    Phone phone(pc, "a");
    pc.host.apps.set({{"dev:editor", "dev", "Editor", true}, {"dev:off", "dev", "Off", false}});
    EXPECT(waitUntil([&] { return has(phone.get().body, "dev:off"); }));
    std::string play = phone.body();
    play.replace(play.find("desktop"), 7, "dev:editor");
    EXPECT_EQ(phone.ask(play).status, 200);
    EXPECT(phone.sees());
    const std::string entry = R"({"id":"dev:editor","kind":"dev","name":"Editor","running":true,)"
                              R"("source":"system","category":"launcher","steamAppId":null,)"
                              R"("hasArt":false,"artEtag":null,)"
                              R"("art":{"cover":{"available":false,"etag":null,"aspect":null},)"
                              R"("hero":{"available":false,"etag":null,"aspect":null},)"
                              R"("logo":{"available":false,"etag":null,"aspect":null},)"
                              R"("icon":{"available":false,"etag":null,"aspect":null}},)"
                              R"("closable":true,"sessionModeHint":"game")";
    EXPECT(has(phone.get().body, entry + "}")); // left out while it is not closing
    const Answer closing = phone.close("dev:editor");
    EXPECT_EQ(closing.status, 200);
    EXPECT(has(closing.body, entry + R"(,"closing":true,"closeState":"closing"})"));
    EXPECT(has(closing.body, R"("app":{"id":"dev:editor","state":"running"})"));
    EXPECT(has(closing.body, R"("video":{"on":"self"},"audio":{"on":"self","route":"picture"})"));
    EXPECT(has(closing.body, R"("ended":null)"));
    EXPECT(waitUntil([&] { return pc.host.apps.calls().ends_with("close dev:editor;"); }));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);

    TEST("the operator's view says it too");
    EXPECT(
        has(pc.adminGet("/api/screen").body, entry + R"(,"closing":true,"closeState":"closing"})"));

    TEST("force=true and force=1 bypass closing dedup and invoke force close on the port");
    const Answer forced = phone.close("dev:editor", "?force=true");
    EXPECT_EQ(forced.status, 200);
    EXPECT(has(forced.body, entry + R"(,"closing":true,"closeState":"closing"})"));
    EXPECT(waitUntil([&] { return pc.host.apps.calls().ends_with("force-close dev:editor;"); }));

    TEST("immediate close refusal surfaces closeState stillRunning for Force close escalation");
    pc.host.apps.closeResult = AppCloseAttempt::Refused;
    EXPECT_EQ(phone.close("dev:editor", "?force=1").status, 200);
    EXPECT(waitUntil([&] {
        return has(phone.get().body,
                   entry + R"(,"closeState":"stillRunning","stillRunning":true})");
    }));
    pc.host.apps.closeResult = AppCloseAttempt::Requested;

    TEST("an app that does not run: 200, and nothing changes");
    const long before = jsonInt(phone.get().json, "epoch");
    EXPECT_EQ(phone.close("dev:off").status, 200);
    EXPECT_EQ(jsonInt(phone.get().json, "epoch"), before);

    TEST("the desktop and OS-shell denylist: 400 even with force=true. Unlisted app: 404");
    EXPECT_EQ(phone.close("desktop").status, 400);
    EXPECT_EQ(phone.close("desktop", "?force=true").status, 400);
    EXPECT_EQ(phone.close("explorer.exe", "?force=true").status, 400);
    EXPECT_EQ(phone.close("Finder", "?force=true").status, 400);
    const Answer unknown = phone.close("nothing");
    EXPECT_EQ(unknown.status, 404);
    EXPECT_EQ(jsonStr(unknown.json, "error"), std::string("unknownApp"));
    EXPECT_EQ(jsonInt(phone.get().json, "epoch"), before);

    TEST("Leave stream (video: none) stops viewing while keeping the running app alive");
    EXPECT_EQ(phone.stop().status, 200);
    EXPECT(phone.wasTold(EndReason::Stopped));
    EXPECT(has(phone.get().body, entry));

    TEST("the app has gone: END says so, and the device that asked reads it");
    EXPECT_EQ(phone.ask(play).status, 200);
    EXPECT(phone.sees());
    pc.host.apps.set({{"dev:editor", "dev", "Editor", false}});
    EXPECT(phone.wasTold(EndReason::AppExited));
    EXPECT(has(phone.get().body,
               R"("ended":{"reason":"appExited","what":"picture","app":"dev:editor")"));

    TEST("virtual captureStrategy surfaces on stream JSON");
    pc.host.picture.strategy = CaptureStrategy::Virtual;
    pc.host.picture.setUnavailable(false);
    EXPECT(waitUntil(
        [&] { return has(pc.adminGet("/api/screen").body, R"("captureStrategy":"virtual")"); }));
    const Answer virtualPlay = phone.ask(phone.body());
    EXPECT_EQ(virtualPlay.status, 200);
    EXPECT(has(virtualPlay.body, R"("captureStrategy":"virtual")"));

    TEST("POST /api/screen/overlay validates input and toggles Cast HUD live");
    EXPECT_EQ(
        read(pc.client.client().Post("/api/screen/overlay", R"({"overlay":"pinned"})", JSON_TYPE))
            .status,
        401);
    EXPECT_EQ(phone.setOverlay(R"({"overlay":"bogus"})").status, 400);
    EXPECT_EQ(phone.setOverlay("{}").status, 400);
    pc.host.cast.set({{4, "cast:4", "Canary TV", "Chromecast"}});
    EXPECT(waitUntil([&] { return has(phone.get("/api/screen/targets").body, "cast:4"); }));
    EXPECT_EQ(phone.write(R"({"app":"desktop","video":"cast:4"})").status, 200);
    EXPECT(waitUntil([&] {
        return pc.host.cast.lastCaptureStrategy() == CaptureStrategy::Virtual &&
               pc.host.cast.lastStartOverlay() == satellite::cast::StreamOverlayMode::Off;
    }));
    const Answer pinned = phone.setOverlay(R"({"overlay":"pinned"})");
    EXPECT_EQ(pinned.status, 200);
    EXPECT(has(pinned.body, R"("ok":true,"overlay":"pinned","appliedToCast":true)"));
    EXPECT(waitUntil([&] { return pc.host.cast.calls().ends_with("overlay 4 pinned;"); }));
    const Answer off = phone.setOverlay(R"({"overlayMode":"off"})");
    EXPECT_EQ(off.status, 200);
    EXPECT(has(off.body, R"("ok":true,"overlay":"off","appliedToCast":true)"));
    EXPECT(waitUntil([&] { return pc.host.cast.calls().ends_with("overlay 4 off;"); }));

    TEST("the screen itself cannot be deleted, and is written with POST alone");
    EXPECT_EQ(read(pc.client.client().Delete("/api/screen", phone.auth())).status, 404);
    EXPECT_EQ(
        read(pc.client.client().Put("/api/screen", phone.auth(), phone.body(), JSON_TYPE)).status,
        404);
}

void testRefusedWrites() {
    TEST("a write that is not one: 400, and nothing changes");
    Pc pc;
    Phone phone(pc, "a");
    const std::string good = phone.body();
    const long before = jsonInt(phone.get().json, "epoch");
    const auto without = [&good](const std::string& what, const std::string& instead) {
        std::string out = good;
        const size_t at = out.find(what);
        EXPECT(at != std::string::npos);
        return at == std::string::npos ? out : out.replace(at, what.size(), instead);
    };
    const std::string salt = hexEncode(phone.salt.data(), phone.salt.size());
    const std::vector<std::string> malformed = {
        without(R"("salt":")" + salt + R"(",)", ""),
        without(salt, ""),
        without(salt, salt.substr(2)),
        without(salt, salt + "00"),
        without(salt, "+f" + salt.substr(2)),
        without(salt, "0x" + salt.substr(2)),
        without(salt, " 0" + salt.substr(2)),
        without("\"" + salt + "\"", "12"),
        "[]",
        "{",
        "",
        "{}",
        R"({"keep":7})",
        R"({"app":""})",
        R"({"app":null,"video":"none"})",
        R"({"app":7,"video":"none"})",
        R"({"video":"other"})",
        R"({"audio":"other"})",
        R"({"audio":"none","video":null})",
        R"({"video":"self"})",
        R"({"audio":"self","keep":7})",
        without(R"("video":"self")", R"("video":"here")"),
        without(R"("video":"self")", R"("video":true)"),
        without(R"("audio":"picture")", R"("audio":"cast:1")"),
        without(R"("viewer":)", R"("keep":-1,"viewer":)"),
        without(R"("viewer":)", R"("described":)"),
        without(R"("maxFps":60)", R"("maxFps":0)"),
        without(R"("maxWidth":1280)", R"("maxWidth":"wide")"),
        without(R"("refreshHz":120)", R"("refreshHz":99999999999)"),
        without(R"("viewer":{)", R"("viewer":{"port":0,"p":{},"q":{)") + "}",
    };
    for (const std::string& body : malformed) EXPECT_EQ(phone.write(body).status, 400);

    TEST("an id the state does not list: 404, by what it was");
    const Answer app = phone.write(without(R"("app":"desktop")", R"("app":"C:\\game.exe")"));
    EXPECT_EQ(app.status, 404);
    EXPECT_EQ(app.body, std::string(R"({"error":"unknownApp"})"));
    const Answer cast = phone.write(without(R"("video":"self")", R"("video":"cast:8f3a")"));
    EXPECT_EQ(cast.status, 404);
    EXPECT_EQ(cast.body, std::string(R"({"error":"unknownTarget"})"));

    TEST("a viewer that can play nothing this PC makes: 422");
    const Answer nothing = phone.write(without(R"("codec":"h264")", R"("codec":"vp9")"));
    EXPECT_EQ(nothing.status, 422);
    EXPECT_EQ(nothing.body, std::string(R"({"error":"nothingPlayable"})"));
    std::string sound = without(R"(["opus"])", R"(["flac"])");
    const std::string mute = sound;
    sound.replace(sound.find(R"("video":"self","audio":"picture")"), 32, R"("audio":"self")");
    EXPECT_EQ(phone.write(sound).status, 422);
    EXPECT_EQ(jsonInt(phone.get().json, "epoch"), before);
    EXPECT_EQ(pc.host.screen.streamCount(), size_t{0});

    TEST("a picture for a viewer that plays no sound this PC makes: served without one");
    const Answer silent = phone.write(mute);
    EXPECT_EQ(silent.status, 200);
    EXPECT(has(silent.body, R"("video":{"on":"self"},"audio":{"on":"none","route":"picture"})"));
}

void testWritesOfOnePart() {
    TEST("with no app and none named: 200 with the state, and nothing changes");
    Pc pc;
    Phone phone(pc, "a");
    const Answer idle = phone.get();
    for (const char* part :
         {R"({"audio":"none"})", R"({"video":"none"})", R"({"audio":"picture"})"}) {
        const Answer same = phone.write(part);
        EXPECT_EQ(same.status, 200);
        EXPECT_EQ(same.body, idle.body);
    }

    TEST("a mute, a sound again and a tile: each says one thing, and the stream goes on");
    EXPECT(phone.shows());
    const uint32_t stream = phone.stream;
    pc.host.apps.set({{"dev:editor", "dev", "Editor", true}});
    EXPECT(waitUntil([&] { return has(phone.get().body, "dev:editor"); }));
    const std::string calls = pc.host.apps.calls();
    const Answer muted = phone.ask(R"({"audio":"none"})");
    EXPECT(has(muted.body, R"("video":{"on":"self"},"audio":{"on":"none","route":"none"})"));
    EXPECT(has(muted.body, R"("app":{"id":"desktop","state":"running"})"));
    const Answer heard = phone.ask(R"({"audio":"picture"})");
    EXPECT(has(heard.body, R"("audio":{"on":"self","route":"picture"})"));
    EXPECT_EQ(pc.host.apps.calls(), calls);
    const Answer tile = phone.ask(R"({"app":"dev:editor"})");
    EXPECT(has(tile.body, R"("app":{"id":"dev:editor","state":"running"})"));
    EXPECT(has(tile.body, R"("video":{"on":"self"},"audio":{"on":"self","route":"picture"})"));
    EXPECT_EQ(phone.stream, stream);
    EXPECT_EQ(phone.viewer->ends.load(), 0U);
}

void testTwoDevices() {
    TEST("the second device takes the picture over, and neither is told who the other is");
    Pc pc;
    Phone first(pc, "canary-first");
    Phone second(pc, "canary-second");
    EXPECT(first.shows());
    const std::string saltOfFirst = jsonStr(jsonObject(first.get().json, "stream"), "salt");
    const uint32_t streamOfFirst = first.stream;
    EXPECT(second.shows());
    EXPECT(first.wasTold(EndReason::TakenOver));
    const Answer seen = first.get();
    EXPECT(has(seen.body, R"("video":{"on":"other"},"audio":{"on":"other","route":"picture"})"));
    EXPECT_EQ(jsonStr(jsonObject(seen.json, "ended"), "reason"), std::string("takenOver"));
    const std::string saltOfSecond = jsonStr(jsonObject(second.get().json, "stream"), "salt");
    const auto tellsNothing = [](const std::string& body, const Phone& other,
                                 const std::string& salt, uint32_t stream) {
        EXPECT(!has(body, other.id) && !has(body, other.name) && !has(body, salt));
        EXPECT(!has(body, std::to_string(stream)));
        EXPECT(!has(body, other.connection) && !has(body, "127.0.0.1"));
        EXPECT(!has(body, hexEncode(other.key.data(), other.key.size())));
    };
    tellsNothing(seen.body, second, saltOfSecond, second.stream);
    tellsNothing(second.get().body, first, saltOfFirst, streamOfFirst);

    TEST("the first takes the sound; the picture's stream is the one it was");
    const uint32_t kept = second.stream;
    first.stream = 0;
    const Answer sound = first.ask(first.body(nullptr, "self"));
    EXPECT(has(sound.body, R"("video":{"on":"other"},"audio":{"on":"self","route":"device"})"));
    EXPECT(waitUntil([&] { return first.viewer->sounds > 20; }));
    const Answer silent = second.get();
    second.follow(silent.json);
    EXPECT_EQ(second.stream, kept);
    EXPECT(!jsonObject(silent.json, "stream").contains("audio"));
    tellsNothing(sound.body, second, saltOfSecond, second.stream);

    TEST("the first is kicked: the second gains no sound, until a write asks for it");
    pc.host.sessions.closeSessionsForDevice(first.id, CLOSE_REASON_KICKED);
    EXPECT(first.wasTold(EndReason::SessionClosed));
    const Answer after = second.get();
    EXPECT(has(after.body, R"("video":{"on":"self"},"audio":{"on":"none","route":"none"})"));
    EXPECT(!jsonObject(after.json, "stream").contains("audio"));
    first.connect();
    const Answer lost = first.get();
    EXPECT(has(lost.body, R"("ended":{"reason":"sessionClosed","what":"sound")"));
    EXPECT_EQ(first.write(R"({"audio":"picture"})").status, 200);
    second.follow(second.get().json);
    EXPECT_EQ(second.stream, kept);
    const uint32_t heard = second.viewer->sounds;
    EXPECT(waitUntil([&] { return second.viewer->sounds > heard + 20; }));

    TEST("a targets read and a refused write say nothing of the other either");
    tellsNothing(first.get("/api/screen/targets").body, second, saltOfSecond, second.stream);
    tellsNothing(first.write("{}").body, second, saltOfSecond, second.stream);
}

void testEveryDoor() {
    Pc pc;
    Phone phone(pc, "a");
    const Phone watcher(pc, "b");
    int watched = 0;
    const auto ends = [&phone, &pc, &watched](EndReason reason) {
        EXPECT(phone.wasTold(reason));
        EXPECT_EQ(pc.host.screen.streamCount(), size_t{0});
        // Whoever still has a session is told by SCREEN_STATE; the switch and the end of
        // the program leave nobody who may be.
        if (!pc.host.sessions.holdsScreenGrant("b")) return;
        watched++;
        EXPECT(waitUntil([&] { return pc.host.notices.lastEpoch == pc.host.epoch.current(); }));
    };
    httplib::Client cli = pc.client.client();
    const std::string pairBody = R"({"deviceId":"a","deviceName":"Phone","protocolVersion":6,)";

    TEST("the device's own DELETE of its session ends the stream");
    EXPECT(phone.shows());
    EXPECT_EQ(read(cli.Delete("/api/connections/" + phone.connection, phone.auth())).status, 200);
    ends(EndReason::SessionClosed);

    TEST("a kick ends it");
    EXPECT(phone.shows());
    EXPECT_EQ(pc.adminDelete("/api/connections/" + phone.connection).status, 200);
    ends(EndReason::SessionClosed);

    TEST("the operator's unpair ends it");
    EXPECT(phone.shows());
    EXPECT_EQ(pc.adminDelete("/api/devices/a").status, 200);
    ends(EndReason::SessionClosed);
    phone.pair();

    TEST("the device's own unpair ends it");
    EXPECT(phone.shows());
    EXPECT_EQ(read(cli.Delete("/api/pair", phone.auth())).status, 200);
    ends(EndReason::SessionClosed);
    phone.pair();

    const auto takeKey = [&phone](const Answer& answer) {
        EXPECT(hexDecode(jsonStr(answer.json, "sharedKey"), phone.key.data(), phone.key.size()));
    };
    TEST("a rotated key ends it");
    EXPECT(phone.shows());
    takeKey(read(
        cli.Post("/api/pair",
                 pairBody + R"("hmacProof":")" + computeHmacProof(phone.key.data(), "a") + R"("})",
                 JSON_TYPE)));
    ends(EndReason::SessionClosed);

    TEST("a pairing anew with the PC's PIN ends it");
    EXPECT(phone.shows());
    pc.pins.openWindow(4);
    takeKey(read(cli.Post("/api/pair",
                          pairBody + R"("pin":")" + pc.pins.snapshot().currentPin + R"("})",
                          JSON_TYPE)));
    ends(EndReason::SessionClosed);

    TEST("a pairing anew that the operator accepts ends it when the new key is handed over");
    EXPECT(phone.shows());
    EXPECT_EQ(read(cli.Post("/api/pair", pairBody + R"("clientPin":"4821"})", JSON_TYPE)).status,
              200);
    EXPECT_EQ(pc.adminPost("/api/pair/respond", R"({"deviceId":"a","accept":true})").status, 200);
    takeKey(read(cli.Get("/api/pair/status?deviceId=a")));
    ends(EndReason::SessionClosed);

    TEST("the operator's stop ends it, and the app stays");
    EXPECT(phone.shows());
    EXPECT_EQ(pc.adminPost("/api/screen/stop").status, 200);
    ends(EndReason::AdminStopped);

    TEST("the switch ends it, and the session's grant says why");
    EXPECT(phone.shows());
    EXPECT_EQ(pc.adminPost("/api/config", R"({"allowScreen":false})").status, 200);
    ends(EndReason::DisabledByHost);
    EXPECT_EQ(jsonStr(phone.connect(), "reason"), std::string("disabledByHost"));
    EXPECT_EQ(pc.adminPost("/api/config", R"({"allowScreen":true})").status, 200);

    TEST("a session replaced without the screen ends it");
    EXPECT(waitUntil([&] { return jsonBool(phone.connect(), "granted"); }));
    EXPECT(phone.shows());
    EXPECT_EQ(
        read(cli.Put("/api/connections", phone.auth(),
                     std::string(R"({"protocolVersion":)") + std::to_string(PROTOCOL_VERSION) + "}",
                     JSON_TYPE))
            .status,
        200);
    ends(EndReason::SessionClosed);

    TEST("the program's end ends it");
    EXPECT(phone.shows());
    pc.host.sessions.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    ends(EndReason::Shutdown);
    EXPECT_EQ(watched, 9);
}

void testAppsStayPrivate() {
    TEST("what is on this PC is for paired devices that may see the screen, and for its owner");
    Pc pc;
    Phone phone(pc, "a");
    pc.host.apps.set({{"canary-app-id", "canaryKind", "Canary App", true}});
    EXPECT(waitUntil([&] { return has(phone.get().body, "Canary App"); }));
    std::string play = phone.body();
    play.replace(play.find("desktop"), 7, "canary-app-id");
    EXPECT_EQ(phone.ask(play).status, 200);
    EXPECT(phone.sees());
    EXPECT(has(pc.adminGet("/api/screen").body, "Canary App"));
    httplib::Client stranger = pc.client.client();
    for (const char* path : {"/api/screen", "/api/screen/targets", "/api/catalog",
                             "/api/server/capabilities", "/api/pair/status"}) {
        const std::string body = read(stranger.Get(path)).body;
        EXPECT(!has(body, "canary") && !has(body, "Canary"));
    }
    for (const char* path : {"/api/debug", "/api/diagnostics", "/api/logs"}) {
        const std::string body = pc.adminGet(path).body;
        EXPECT_TELLING(!has(body, "canary") && !has(body, "Canary"),
                       std::string(path) + " leaked canary: " + body.substr(0, 600));
    }
    EXPECT(!pc.host.log.has("anary"));

    TEST("and what its owner called their speakers is for the owner alone");
    EXPECT_EQ(jsonStr(pc.adminGet("/api/screen").json, "soundOutput"), std::string(OUTPUT_NAME));
    EXPECT(!has(phone.get().body, OUTPUT_NAME));
}

void testUnmeasured() {
    TEST("a figure nobody measured is left out of the operator's view; a measured 0 is there");
    ScreenOverview view;
    view.viewers.resize(1);
    EXPECT(!has(satellite::jsonDump(screenOverviewJson(view)), "lossPerMillion"));
    view.viewers[0].lossPerMillion = 0;
    EXPECT(has(satellite::jsonDump(screenOverviewJson(view)), R"("lossPerMillion":0)"));

    TEST("an app Satellite looks for is found when the PC lists one of its kind");
    view.apps = {{{"steam", "steamBigPicture", "Steam Big Picture", false}, false}};
    const std::string found = satellite::jsonDump(screenOverviewJson(view));
    EXPECT(has(found, R"("name":"Steam Big Picture","found":true})"));
    EXPECT(has(found, R"("name":"Playnite","found":false})"));
}

void testPortChange() {
    TEST("another port ends the stream on the old one, and is then the one offered");
    Pc pc;
    Phone phone(pc, "a");
    EXPECT(phone.shows());
    const uint16_t old = pc.host.socket.port();
    const uint16_t next = freePort();
    const Answer set =
        pc.adminPost("/api/config", R"({"screenPort":)" + std::to_string(next) + "}");
    EXPECT(!jsonBool(set.json, "screenPortRejected", true));
    EXPECT(phone.wasTold(EndReason::Stopped));
    EXPECT_TELLING(waitUntil([&] { return pc.host.socket.port() == next; }),
                   "asked for " << next << " after " << old << ", on " << pc.host.socket.port()
                                << (pc.host.log.has("cannot be opened for the screen")
                                        ? ", which the PC says it could not open"
                                        : ", and the PC did not say it could not open it"));
    phone.relay.reset();
    EXPECT(phone.shows());
}

void testTheOperator() {
    TEST("the operator's view: the switch, who is viewing by name, and how the stream does");
    Pc pc;
    Phone phone(pc, "canary-device");
    EXPECT(phone.shows());
    const Answer view = pc.adminGet("/api/screen");
    EXPECT_EQ(view.status, 200);
    EXPECT(jsonBool(view.json, "allowScreen") && jsonBool(view.json, "available"));
    EXPECT(has(view.body, R"("deviceId":"canary-device")"));
    const std::string viewerSaltHex = hexEncode(phone.salt.data(), phone.salt.size());
    EXPECT(has(view.body,
               R"("video":{"codec":"h264","chroma":"420","width":1280,"height":720,"fps":60,)"
               R"("hdr":"sdr","bitDepth":8,"colorSpace":"bt709",)"
               R"("displayMode":"physical_mirror","virtualRefreshHz":60,)"
               R"("cursorChannel":false,"fecMode":"gf8"})"));
    EXPECT(has(view.body, R"("app":{"id":"desktop","state":"running"})"));
    const std::string place = R"("on":"device","name":"Phone of canary-device",)"
                              R"("deviceId":"canary-device")";
    EXPECT(has(view.body, R"("video":{)" + place + "}"));
    EXPECT(has(view.body, R"("audio":{)" + place + R"(,"route":"picture"})"));
    EXPECT(has(view.body, R"("reason":"","soundReason":"")"));
    EXPECT(has(view.body, R"("lookedFor":[)"
                          R"({"kind":"steamBigPicture","name":"Steam Big Picture","found":false},)"
                          R"({"kind":"playnite","name":"Playnite","found":false}])"));
    EXPECT_EQ(jsonInt(view.json, "portInSettings"), jsonInt(view.json, "port"));
    EXPECT(!has(view.body, "salt"));
    EXPECT(!has(view.body, viewerSaltHex));
    EXPECT(!pc.host.log.has(viewerSaltHex));
    const Json viewer = view.json["viewers"][0];
    EXPECT(jsonInt(viewer, "sentFps") > 0 && jsonInt(viewer, "sentBitsPerSecond") > 0);
    EXPECT_EQ(jsonInt(viewer, "orderedFps"), 60L);
    EXPECT(viewer.contains("behind") && !jsonBool(viewer, "behind", true));
    EXPECT(jsonInt(view.json, "sendBufferBytes") > 0);

    TEST("the same document is pushed to the dashboard");
    std::string events;
    pc.admin.client().Get("/api/events", [&events](const char* data, size_t size) {
        events.append(data, size);
        return !has(events, "event: screen\n") || !events.ends_with("\n\n");
    });
    EXPECT(has(events, "event: screen\ndata: {\"allowScreen\":true"));

    TEST("the debug counters move, and name nobody: they go into the diagnostics file");
    const Answer debug = pc.adminGet("/api/debug");
    const Json screen = jsonObject(debug.json, "screen");
    EXPECT(has(debug.body, R"("streams":[{"opened":true,)"));
    EXPECT(has(debug.body, R"("bitsPerSecond":)") && has(debug.body, R"("roundTripUs":)"));
    EXPECT(jsonInt(jsonObject(screen, "lane"), "framesSent") > 0);
    for (const char* figure : {"sentFps", "orderedFps", "behind"}) {
        EXPECT_TELLING(screen["streams"][0].contains(figure), figure);
    }
    EXPECT(!has(debug.body, "canary-device"));
    EXPECT(!has(debug.body, viewerSaltHex));
    const Answer diag = pc.adminGet("/api/diagnostics");
    EXPECT(!has(diag.body, "canary-device"));
    EXPECT(!has(diag.body, viewerSaltHex));
    EXPECT(!has(events, viewerSaltHex));

    TEST("a check while a device is viewing answers, and the viewer keeps its picture");
    EXPECT(jsonBool(pc.adminPost("/api/screen/selftest").json, "ok"));
    EXPECT_EQ(phone.viewer->ends.load(), 0U);

    TEST("the check answers what it used, or the step that failed, why, and its number");
    phone.stop();
    const Answer check = pc.adminPost("/api/screen/selftest");
    EXPECT_EQ(check.status, 200);
    EXPECT_TELLING(jsonBool(check.json, "ok") && jsonInt(check.json, "frames") > 1, check.body);
    EXPECT(has(check.body, R"("source":{"width":1920,"height":1080,"refreshHz":60})"));
    EXPECT(has(check.body, R"("sound":{"sampleRate":48000,"channels":2})"));
    EXPECT(check.json.contains("meanEncodeUs") && !check.json.contains("failedStep"));
    pc.host.picture.how = BreakablePicture::Break::Refuses;
    const Answer failed = pc.adminPost("/api/screen/selftest");
    EXPECT_EQ(failed.status, 200);
    EXPECT(!jsonBool(failed.json, "ok", true));
    EXPECT_EQ(jsonStr(failed.json, "failedStep"), std::string("encode"));
    EXPECT_EQ(jsonStr(failed.json, "reason"), std::string("graphicsFailed"));
    EXPECT_EQ(jsonInt(failed.json, "code"), -12903L);
    // What did not work has no figure.
    EXPECT(!failed.json.contains("source") && !failed.json.contains("meanEncodeUs"));
    EXPECT(failed.json.contains("sound"));

    TEST("choose-screen triggers consent and returns the refreshed overview");
    pc.host.picture.how = BreakablePicture::Break::No;
    pc.host.picture.notPermitted = true;
    const Answer chosen = pc.adminPost("/api/screen/choose-screen");
    EXPECT_EQ(chosen.status, 200);
    EXPECT_EQ(pc.host.picture.consentCalls.load(), 1U);
    EXPECT(jsonBool(chosen.json, "available"));

    TEST("screenRestoreToken never leaks into diagnostics");
    g_configStore->update([](Config& cfg) {
        cfg.screenRestoreToken = "canary-restore-token-9999";
        return true;
    });
    const Answer diagAfterToken = pc.adminGet("/api/diagnostics");
    EXPECT_EQ(diagAfterToken.status, 200);
    EXPECT(!has(diagAfterToken.body, "canary-restore-token-9999"));
}

void testTheRecordingPermission() {
    TEST("the system's page where recording is permitted opens on the PC");
    Pc pc;
    const int before = permissionPagesOpened;
    EXPECT_EQ(pc.adminPost("/api/screen/open-system-settings").status, 200);
    EXPECT_EQ(permissionPagesOpened.load(), before + 1);

    TEST("a system that asks for no such permission has no page to open");
    satellite::test::LoopbackServer bare;
    registerAdminRoutes(bare.server, RouteServices{pc.host.sessions, pc.pins}, nullptr);
    EXPECT(bare.start());
    EXPECT_EQ(read(bare.client().Post("/api/screen/open-system-settings", "{}", JSON_TYPE)).status,
              503);
}

void testD95RoutesAndTelemetry() {
    TEST("D-95: /api/server/capabilities exposes host.screen & host.sound, /api/screen exposes "
         "canonical 14-field stream.telemetry, and restore-displays / confirm-blanking work");
    Pc pc;
    Phone phone(pc, "a");

    // Capabilities includes additive D-95 screen & sound capability fields
    const Answer caps = read(pc.client.client().Get("/api/server/capabilities"));
    EXPECT_EQ(caps.status, 200);
    const Json hostObj = jsonObject(caps.json, "host");
    const Json screenCaps = jsonObject(hostObj, "screen");
    const Json soundCaps = jsonObject(hostObj, "sound");
    EXPECT(screenCaps.contains("strategyConfigured"));
    EXPECT(screenCaps.contains("strategyActive"));
    EXPECT(screenCaps.contains("strategies"));
    EXPECT(screenCaps.contains("hdr10Supported"));
    EXPECT(screenCaps.contains("blankPhysicalSupported"));
    EXPECT(soundCaps.contains("strategyConfigured"));
    EXPECT(soundCaps.contains("strategyActive"));
    EXPECT(soundCaps.contains("periodMs"));

    // Live stream returns canonical 14-field stream.telemetry without bumping epoch
    EXPECT(phone.shows());
    const uint32_t epochBefore = pc.host.epoch.current();
    const Answer doc = phone.get();
    EXPECT_EQ(doc.status, 200);
    const Json stream = jsonObject(doc.json, "stream");
    EXPECT(stream.contains("telemetry"));
    const Json tel = jsonObject(stream, "telemetry");
    for (const char* field :
         {"captureUs", "encodeUs", "hostQueueUs", "networkRttUs", "clientDecodeUs",
          "clientPipelineUs", "fps", "bitrateBps", "lossPerMillion", "codec", "hdr", "displayMode",
          "strategyActive", "soundStrategyActive"}) {
        EXPECT_TELLING(tel.contains(field), "missing canonical telemetry field: " << field);
    }
    EXPECT_EQ(pc.host.epoch.current(), epochBefore);

    // POST /api/config validates D-95 enums and arms blanking confirmation
    const Answer badEnum =
        pc.adminPost("/api/config", R"({"screenDisplayStrategy":"bogus","screenHdrMode":"vivid"})");
    EXPECT_EQ(badEnum.status, 200);
    EXPECT(jsonBool(badEnum.json, "screenDisplayStrategyRejected"));
    EXPECT(jsonBool(badEnum.json, "screenHdrModeRejected"));

    const Answer arm = pc.adminPost("/api/config", R"({"screenBlankPhysicalMonitors":true})");
    EXPECT_EQ(arm.status, 200);
    EXPECT(jsonBool(arm.json, "ok"));
    EXPECT(jsonBool(pc.adminGet("/api/status").json, "screenBlankPhysicalMonitors"));

    // Confirm via canonical route and alias route, and restore displays
    const Answer confirm = pc.adminPost("/api/screen/confirm-blank-monitors");
    EXPECT_EQ(confirm.status, 200);
    EXPECT(!jsonBool(confirm.json, "blankConfirmPending", true));

    const Answer confirmAlias = pc.adminPost("/api/screen/confirm-blanking");
    EXPECT_EQ(confirmAlias.status, 200);

    const Answer restored = pc.adminPost("/api/screen/restore-displays");
    EXPECT_EQ(restored.status, 200);
    EXPECT(!jsonBool(restored.json, "physicalMonitorsBlanked", true));
    EXPECT(!jsonBool(restored.json, "blankConfirmPending", true));
    EXPECT(!jsonBool(pc.adminGet("/api/status").json, "screenBlankPhysicalMonitors", true));
}

void testD103QuickSettingsAndProbedCapabilities() {
    TEST("D-103: POST /api/screen accepts quickSettings-only & sessionMode-only payloads, "
         "maxBitrateKbps: 0 resets to Auto, and GET /api/server/capabilities reports real probed "
         "encoders & limits");
    Pc pc;
    Phone phone(pc, "a");

    // Capabilities reports real probed encoders/codecs (SyntheticPicture has H.264), pacingModes,
    // physicalMaxRefreshHz, and liveReconfigureSupported.
    const Answer caps = read(pc.client.client().Get("/api/server/capabilities"));
    EXPECT_EQ(caps.status, 200);
    const Json screenCaps = jsonObject(jsonObject(caps.json, "host"), "screen");
    EXPECT(screenCaps.contains("codecs") && screenCaps["codecs"].is_array());
    EXPECT(screenCaps.contains("encoders") && screenCaps["encoders"].is_array());
    EXPECT(!screenCaps["encoders"].empty());
    EXPECT_EQ(screenCaps["encoders"][0]["codec"].get<std::string>(), std::string("h264"));
    EXPECT(screenCaps["encoders"][0].contains("maxWidth"));
    EXPECT(screenCaps["encoders"][0].contains("maxHeight"));
    EXPECT(screenCaps["encoders"][0].contains("hdr10"));
    EXPECT(screenCaps["encoders"][0].contains("chroma444"));
    EXPECT_EQ(jsonInt(screenCaps, "physicalMaxRefreshHz"), 60L);
    EXPECT(jsonBool(screenCaps, "liveReconfigureSupported"));
    EXPECT(screenCaps.contains("pacingModes") && screenCaps["pacingModes"].size() == 3U);

    // Start streaming, then send live quickSettings-only and sessionMode-only POST /api/screen.
    EXPECT(phone.shows());
    const uint32_t streamId = phone.stream;
    const uint32_t startsBefore = pc.host.picture.starts.load();

    // Fast Path 1: bitrate cap + pacingMode (zero restart, same streamId).
    const Answer cap = phone.write(R"({"keep":)" + std::to_string(streamId) +
                                   R"(,"quickSettings":{"maxBitrateKbps":12000,)"
                                   R"("pacingMode":"lowest_latency"}})");
    EXPECT_EQ(cap.status, 200);
    EXPECT_EQ(jsonInt(jsonObject(cap.json, "stream"), "id"), static_cast<long>(streamId));
    EXPECT_EQ(pc.host.picture.starts.load(), startsBefore);
    EXPECT_EQ(pc.host.picture.reconfigures.load(), 0U);

    // Clear bitrate override back to Auto via explicit 0 (zero restart, same streamId).
    const Answer clearCap = phone.write(R"({"keep":)" + std::to_string(streamId) +
                                        R"(,"quickSettings":{"maxBitrateKbps":0,)"
                                        R"("pacingMode":"smooth"}})");
    EXPECT_EQ(clearCap.status, 200);
    EXPECT_EQ(jsonInt(jsonObject(clearCap.json, "stream"), "id"), static_cast<long>(streamId));
    EXPECT_EQ(pc.host.picture.starts.load(), startsBefore);
    EXPECT_EQ(pc.host.picture.reconfigures.load(), 0U);

    // SessionMode-only live update without app/video/audio succeeds.
    const Answer sm = phone.write(R"({"sessionMode":"game"})");
    EXPECT_EQ(sm.status, 200);
    EXPECT_EQ(jsonStr(sm.json, "sessionMode"), std::string("game"));

    // Optional quickSettings.sessionMode fallback when top-level sessionMode is absent,
    // and top-level sessionMode wins when both are present.
    const Answer smFallback = phone.write(R"({"quickSettings":{"sessionMode":"desktop"}})");
    EXPECT_EQ(smFallback.status, 200);
    EXPECT_EQ(jsonStr(smFallback.json, "sessionMode"), std::string("desktop"));
    const Answer smTopWins =
        phone.write(R"({"sessionMode":"game","quickSettings":{"sessionMode":"desktop"}})");
    EXPECT_EQ(smTopWins.status, 200);
    EXPECT_EQ(jsonStr(smTopWins.json, "sessionMode"), std::string("game"));

    // Fast Path 2: live resolution/FPS change via quickSettings-only preserves streamId.
    const Answer lowRes = phone.write(R"({"keep":)" + std::to_string(streamId) +
                                      R"(,"quickSettings":{"maxWidth":640,"maxHeight":360,)"
                                      R"("maxFps":30,"hdr":"sdr"}})");
    EXPECT_EQ(lowRes.status, 200);
    const Json lowVideo = jsonObject(jsonObject(lowRes.json, "stream"), "video");
    EXPECT_EQ(jsonInt(jsonObject(lowRes.json, "stream"), "id"), static_cast<long>(streamId));
    EXPECT_EQ(jsonInt(lowVideo, "width"), 640L);
    EXPECT_EQ(jsonInt(lowVideo, "height"), 360L);
    EXPECT_EQ(jsonInt(lowVideo, "fps"), 30L);
    EXPECT_EQ(jsonStr(lowVideo, "hdr"), std::string("sdr"));
    EXPECT(waitUntil([&] { return pc.host.picture.reconfigures.load() >= 1U; }));

    // Reverting to Auto via 0 restores original negotiated 1280x720@60 on same streamId.
    const Answer autoRes = phone.write(R"({"keep":)" + std::to_string(streamId) +
                                       R"(,"quickSettings":{"maxWidth":0,"maxHeight":0,)"
                                       R"("maxFps":0,"hdr":"auto"}})");
    EXPECT_EQ(autoRes.status, 200);
    const Json autoVideo = jsonObject(jsonObject(autoRes.json, "stream"), "video");
    EXPECT_EQ(jsonInt(jsonObject(autoRes.json, "stream"), "id"), static_cast<long>(streamId));
    EXPECT_EQ(jsonInt(autoVideo, "width"), 1280L);
    EXPECT_EQ(jsonInt(autoVideo, "height"), 720L);
    EXPECT_EQ(jsonInt(autoVideo, "fps"), 60L);
    EXPECT_EQ(phone.viewer->ends.load(), 0U);
}

void testD104RichLibraryAndArtworkRoutes() {
    TEST("D-104: GET /api/screen/library emits enriched metadata, catalogVersion, and ETag 304 "
         "caching");
    Pc pc;
    Phone phone(pc, "a");

    FoundApp game;
    game.id = "steam:1091500";
    game.kind = "game";
    game.name = "Cyberpunk 2077";
    game.sortTitle = "cyberpunk 2077";
    game.running = false;
    game.source = "steam";
    game.category = "game";
    game.steamAppId = 1091500ULL;
    game.installed = true;
    game.lastPlayed = 1735241200ULL;
    game.playtimeMinutes = 4120U;
    game.sizeOnDiskBytes = 74892140544ULL;
    game.releaseYear = 2020U;
    game.genres = {"RPG", "Action"};
    game.favorite = true;
    game.hidden = false;
    game.hasArt = true;
    game.artEtag = "\"c-1111\"";
    game.art.cover = {true, "\"c-1111\"", "2:3"};
    game.art.hero = {true, "\"h-2222\"", "16:9"};
    game.art.logo = {true, "\"l-3333\"", ""};
    game.art.icon = {true, "\"i-4444\"", "1:1"};

    const std::string jpegBytes("\xFF\xD8\xFF\xE0"
                                "JFIFDATA",
                                12);
    const std::string pngBytes("\x89PNG\r\n\x1a\nPNGDATA", 15);
    const std::string webpBytes("RIFF\x24\x00\x00\x00WEBPVP8 ", 16);

    // Intentionally supply mismatched contentType strings on the fake port to prove
    // routes_client derives Content-Type strictly from verified magic bytes.
    pc.host.apps.setArt(game.id, AppArtVariant::Capsule, {"image/png", "\"c-1111\"", jpegBytes});
    pc.host.apps.setArt(game.id, AppArtVariant::Hero,
                        {"application/octet-stream", "\"h-2222\"", webpBytes});
    pc.host.apps.setArt(game.id, AppArtVariant::Logo, {"image/jpeg", "\"l-3333\"", pngBytes});
    pc.host.apps.setArt(game.id, AppArtVariant::Icon, {"", "\"i-4444\"", pngBytes});
    pc.host.apps.setArt("steam:bogus", AppArtVariant::Capsule,
                        {"image/png", "\"c-bad\"", "<html>not-image</html>"});
    pc.host.apps.setLibrary({game}, /*version=*/7U);

    EXPECT(waitUntil([&] {
        const Answer check = phone.get("/api/screen/library");
        return check.status == 200 && has(check.body, "steam:1091500");
    }));

    const Answer lib = phone.get("/api/screen/library", "fr");
    EXPECT_EQ(lib.status, 200);
    EXPECT_EQ(lib.header("Vary"), std::string("Accept-Language"));
    const long epoch = jsonInt(lib.json, "epoch");
    EXPECT_EQ(jsonInt(lib.json, "catalogVersion"), 7L);
    const std::string expectedEtag = "\"lib-7-" + std::to_string(epoch) + "-fr\"";
    EXPECT_EQ(lib.header("ETag"), expectedEtag);

    // Conditional GET with matching ETag -> 304 Not Modified.
    const Answer lib304 =
        phone.getWith("/api/screen/library", {{"If-None-Match", expectedEtag}}, "fr");
    EXPECT_EQ(lib304.status, 304);
    EXPECT_EQ(lib304.header("ETag"), expectedEtag);
    EXPECT_EQ(lib304.header("Vary"), std::string("Accept-Language"));

    // Verify all D-104 additive fields on the game entry.
    const Json& appsArr = lib.json["apps"];
    EXPECT(appsArr.is_array() && appsArr.size() >= 2U);
    const Json* foundGame = nullptr;
    for (const Json& entry : appsArr) {
        if (jsonStr(entry, "id") == "steam:1091500") foundGame = &entry;
    }
    EXPECT(foundGame != nullptr);
    if (foundGame != nullptr) {
        EXPECT_EQ(jsonStr(*foundGame, "sortTitle"), std::string("cyberpunk 2077"));
        EXPECT(jsonBool(*foundGame, "installed"));
        EXPECT_EQ(foundGame->at("lastPlayed").get<uint64_t>(), 1735241200ULL);
        EXPECT_EQ(foundGame->at("playtimeMinutes").get<uint32_t>(), 4120U);
        EXPECT_EQ(foundGame->at("sizeOnDiskBytes").get<uint64_t>(), 74892140544ULL);
        EXPECT_EQ(foundGame->at("releaseYear").get<uint16_t>(), 2020U);
        EXPECT(foundGame->at("genres").is_array() && foundGame->at("genres").size() == 2U);
        EXPECT_EQ(foundGame->at("genres")[0].get<std::string>(), std::string("RPG"));
        EXPECT(jsonBool(*foundGame, "favorite"));
        EXPECT(!jsonBool(*foundGame, "hidden", true));
        const Json art = jsonObject(*foundGame, "art");
        EXPECT(jsonBool(jsonObject(art, "cover"), "available"));
        EXPECT_EQ(jsonStr(jsonObject(art, "cover"), "etag"), std::string("\"c-1111\""));
        EXPECT_EQ(jsonStr(jsonObject(art, "cover"), "aspect"), std::string("2:3"));
        EXPECT(jsonBool(jsonObject(art, "hero"), "available"));
        EXPECT_EQ(jsonStr(jsonObject(art, "hero"), "etag"), std::string("\"h-2222\""));
        EXPECT_EQ(jsonStr(jsonObject(art, "hero"), "aspect"), std::string("16:9"));
        EXPECT(jsonBool(jsonObject(art, "logo"), "available"));
        EXPECT_EQ(jsonStr(jsonObject(art, "logo"), "etag"), std::string("\"l-3333\""));
        EXPECT_EQ(jsonStr(jsonObject(art, "logo"), "aspect"), std::string("wide"));
        EXPECT(jsonBool(jsonObject(art, "icon"), "available"));
        EXPECT_EQ(jsonStr(jsonObject(art, "icon"), "etag"), std::string("\"i-4444\""));
        EXPECT_EQ(jsonStr(jsonObject(art, "icon"), "aspect"), std::string("1:1"));
    }

    // Incrementing catalogVersion invalidates the previous library ETag cleanly.
    pc.host.apps.setCatalogVersion(8U);
    const Answer libUpdated =
        phone.getWith("/api/screen/library", {{"If-None-Match", expectedEtag}}, "fr");
    EXPECT_EQ(libUpdated.status, 200);
    EXPECT_EQ(jsonInt(libUpdated.json, "catalogVersion"), 8L);
    EXPECT_EQ(libUpdated.header("ETag"), "\"lib-8-" + std::to_string(epoch) + "-fr\"");

    TEST("D-104: GET /api/screen/apps/{id}/art supports ?kind= and ?variant=, magic-byte "
         "Content-Type, nosniff, Cache-Control, and 304 Not Modified");
    constexpr const char* EXPECTED_CC = "private, max-age=86400, must-revalidate";

    const Answer cover = phone.get("/api/screen/apps/steam:1091500/art?kind=cover");
    EXPECT_EQ(cover.status, 200);
    EXPECT_EQ(cover.header("Content-Type"), std::string("image/jpeg"));
    EXPECT_EQ(cover.header("ETag"), std::string("\"c-1111\""));
    EXPECT_EQ(cover.header("Cache-Control"), std::string(EXPECTED_CC));
    EXPECT_EQ(cover.header("X-Content-Type-Options"), std::string("nosniff"));
    EXPECT_EQ(cover.body, jpegBytes);

    const Answer hero = phone.get("/api/screen/apps/steam:1091500/art?variant=hero");
    EXPECT_EQ(hero.status, 200);
    EXPECT_EQ(hero.header("Content-Type"), std::string("image/webp"));
    EXPECT_EQ(hero.header("ETag"), std::string("\"h-2222\""));
    EXPECT_EQ(hero.header("X-Content-Type-Options"), std::string("nosniff"));
    EXPECT_EQ(hero.body, webpBytes);

    const Answer logo = phone.get("/api/screen/apps/steam:1091500/artwork?kind=logo");
    EXPECT_EQ(logo.status, 200);
    EXPECT_EQ(logo.header("Content-Type"), std::string("image/png"));
    EXPECT_EQ(logo.header("ETag"), std::string("\"l-3333\""));
    EXPECT_EQ(logo.body, pngBytes);

    const Answer icon = phone.get("/api/screen/apps/steam:1091500/art?kind=icon");
    EXPECT_EQ(icon.status, 200);
    EXPECT_EQ(icon.header("Content-Type"), std::string("image/png"));
    EXPECT_EQ(icon.header("ETag"), std::string("\"i-4444\""));

    // Conditional GET with matching ETag returns 304 + ETag + Cache-Control + nosniff.
    const Answer art304 = phone.getWith("/api/screen/apps/steam:1091500/art?variant=hero",
                                        {{"If-None-Match", "\"h-2222\""}});
    EXPECT_EQ(art304.status, 304);
    EXPECT_EQ(art304.header("ETag"), std::string("\"h-2222\""));
    EXPECT_EQ(art304.header("Cache-Control"), std::string(EXPECTED_CC));
    EXPECT_EQ(art304.header("X-Content-Type-Options"), std::string("nosniff"));
    EXPECT(art304.body.empty());

    // Non-image magic bytes and unknown apps return 404.
    EXPECT_EQ(phone.get("/api/screen/apps/steam:bogus/art?kind=cover").status, 404);
    EXPECT_EQ(phone.get("/api/screen/apps/steam:missing/art?kind=cover").status, 404);
}

void testAudioStreamBitrateAndSoundStrategyQuickSettings() {
    TEST("Audio stream: stream.audio exposes bitrateKbps and quickSettings.soundStrategy "
         "switches capture strategy live while respecting owner policy");
    Pc pc;
    Phone phone(pc, "a");

    EXPECT(phone.shows());
    const uint32_t streamId = phone.stream;
    const Json initial = phone.get("/api/screen").json;
    const Json initialAudio = jsonObject(jsonObject(initial, "stream"), "audio");
    EXPECT_EQ(jsonStr(initialAudio, "codec"), std::string("opus"));
    EXPECT_EQ(jsonInt(initialAudio, "channels"), 2L);
    EXPECT_EQ(jsonInt(initialAudio, "bitrateKbps"), 128L);

    // Live override to loopback_shared preserves streamId and updates stream.audio.soundStrategy.
    const Answer shared = phone.write(R"({"keep":)" + std::to_string(streamId) +
                                      R"(,"quickSettings":{"soundStrategy":"loopback_shared"}})");
    EXPECT_EQ(shared.status, 200);
    EXPECT_EQ(jsonInt(jsonObject(shared.json, "stream"), "id"), static_cast<long>(streamId));
    EXPECT_EQ(jsonStr(jsonObject(jsonObject(shared.json, "stream"), "audio"), "soundStrategy"),
              std::string("loopback_shared"));
    EXPECT_EQ(
        jsonStr(jsonObject(jsonObject(shared.json, "stream"), "telemetry"), "soundStrategyActive"),
        std::string("loopback_shared"));

    // Resetting back to auto succeeds cleanly on the same streamId.
    const Answer backToAuto = phone.write(R"({"keep":)" + std::to_string(streamId) +
                                          R"(,"quickSettings":{"soundStrategy":"auto"}})");
    EXPECT_EQ(backToAuto.status, 200);
    EXPECT_EQ(jsonInt(jsonObject(backToAuto.json, "stream"), "id"), static_cast<long>(streamId));

    // Bitrate helper covers mono, stereo, 5.1, and 7.1 Opus targets.
    EXPECT_EQ(satellite::screen::audioBitrateKbpsForChannels(1U), 80U);
    EXPECT_EQ(satellite::screen::audioBitrateKbpsForChannels(2U), 128U);
    EXPECT_EQ(satellite::screen::audioBitrateKbpsForChannels(6U), 256U);
    EXPECT_EQ(satellite::screen::audioBitrateKbpsForChannels(8U), 320U);
}

} // namespace

int main() {
    if (sodium_init() < 0 || !netInit()) return 1;
    char name[] = "/tmp/satellite-routes-XXXXXX";
    const char* const made = mkdtemp(name);
    if (made == nullptr) return 1;
    setenv("HOME", made, 1);
    setenv("XDG_CONFIG_HOME", made, 1);
    return satellite::test::runMain("test_routes_screen", [made] {
        const std::filesystem::path home = made;
        // The first change of any setting switches autostart as well (core/config_effects.h), which
        // would tell the PC's systemd or launchd.
        const satellite::test::StartedPrograms started;
        g_configStore = std::make_unique<ConfigStore>(Config{}, saveConfig);
        g_appRunning = true;
        g_webDir = WEB_DIR;
        logWriter().start(std::make_unique<DiscardingLogSink>());
        testWhoMayAsk();
        testOffAndOnAgain();
        testTheDocument();
        testCastDevices();
        testCastForTheOperator();
        testClosingAnApp();
        testRefusedWrites();
        testWritesOfOnePart();
        testTwoDevices();
        testEveryDoor();
        testAppsStayPrivate();
        testUnmeasured();
        testPortChange();
        testTheOperator();
        testTheRecordingPermission();
        testD95RoutesAndTelemetry();
        testD103QuickSettingsAndProbedCapabilities();
        testD104RichLibraryAndArtworkRoutes();
        testAudioStreamBitrateAndSoundStrategyQuickSettings();
        logWriter().stop();
        g_configStore.reset();
        satellite::test::removeTestDir(home);
    });
}
