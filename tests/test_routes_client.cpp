// SPDX-License-Identifier: LGPL-3.0-or-later
// In-process route tests for the sender-facing client API (routes_client.cpp):
// clientAuthed accept/reject (missing/invalid proof, unknown device, body-key
// fallback), the terminal-401 machine codes (NOT_PAIRED / BAD_PROOF), the
// protocol-version 409 path, pairing paths A (server PIN, with and without a
// client X25519 key) and B (dish PIN + status poll), key rotation, self-unpair,
// and the session/controller CRUD surface.
//
// The routes are registered on a plain loopback httplib::Server (production
// wraps the same table in an SSLServer; route behavior is transport-
// independent) and driven with httplib::Client. SessionService runs against
// bare port stubs, so no virtual-gamepad backend is needed. Hermeticity: HOME
// and XDG_CONFIG_HOME are redirected into a per-run tmpdir, and the settings
// are in memory alone, so nothing touches the real user profile.
#include "../src/adapters/controller_db_adapter.h"
#include "../src/core/controller_db_service.h"
#include "../src/core/json.h"
#include "../src/core/log_writer.h"
#include "../src/core/session_service.h"
#include "../src/core/version.h"
#include "../src/net/pairing.h"
#include "../src/net/pairing_service.h"
#include "../src/net/routes_client.h"
#include "../src/net/session_crypto.h"
#include "config.h" // bare platform seam: resolved per-OS by the test target
#include "crypto.h"

#include <sodium.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "loopback_server.h"
#include "test_util.h"
#include "core/bits.h"

namespace bits = satellite::bits;

using satellite::Json;
using satellite::jsonBool;
using satellite::jsonInt;
using satellite::jsonObject;
using satellite::jsonParse;
using satellite::jsonStr;

// Per-run tmp dir as HOME + XDG_CONFIG_HOME (macOS config lives under
// ~/Library/..., Linux under $XDG_CONFIG_HOME), so what the routes look for
// beside the settings is looked for in the sandbox.
struct TempHome {
    std::string path;
    std::filesystem::path dir;
    TempHome() {
        char tmpl[] = "/tmp/satellite-routes-XXXXXX";
        char* d = mkdtemp(tmpl);
        path = (d != nullptr) ? d : "/tmp";
        dir = path;
        setenv("HOME", path.c_str(), 1);
        setenv("XDG_CONFIG_HOME", path.c_str(), 1);
    }
    // Called before the results are tallied so a tmpdir that cannot be removed
    // is a failed test, not a stray directory nobody hears about; the
    // destructor only covers the early-exit paths.
    void cleanup() {
        if (path.rfind("/tmp/satellite-routes-", 0) != 0) return;
        satellite::test::removeTestDir(dir);
        path.clear();
    }
    ~TempHome() { cleanup(); }
};

// Bare port stubs (same shape as test_receiver.cpp): plug/submit succeed so
// descriptor applies report ok; nothing touches a real backend.
struct StubGamepad : IGamepadPort {
    bool ensureBusOpen() override { return true; }
    void closeBus() override {}
    bool isBusOpen() const override { return true; }
    bool pluginDevice(uint32_t, GamepadIdentity) override { return true; }
    bool supportsIdentity(GamepadIdentity) const override { return true; }
    bool unplugDevice(uint32_t) override { return true; }
    bool submitReport(uint32_t, const GamepadReport&) override { return true; }
    void setRumbleCallback(RumbleCallback) override {}
};

struct StubClient : IClientPort {
    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {}
    void sendSessionClose(const Connection&, uint8_t) override { closeNotifies++; }
    void sendRumble(const Connection&, uint8_t, const RumbleReport&) override {}
    void sendLightbar(const Connection&, uint8_t, uint8_t, uint8_t, uint8_t) override {}
    void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {}
    void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override {}
    void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                          size_t) override {}
    void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                         size_t) override {}
    void sendMicLed(const Connection&, uint8_t, uint8_t) override {}
    void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
    int closeNotifies = 0;
};

struct StubLog : ILogPort {
    void logMsg(LogLevel, const std::string&, const std::string&) override {}
};

struct DiscardingLogSink : satellite::ILogSink {
    bool write(std::string_view) override { return true; }
    bool flush() override { return true; }
    bool rotateIfDue() override { return false; }
    void purge() override {}
};

constexpr std::chrono::seconds LOG_FLUSH_DEADLINE{5};

static Json parseJson(const std::string& body) {
    Json j;
    if (!jsonParse(body, j)) return {};
    return j;
}

static bool isHex(const std::string& s, size_t chars) {
    return s.size() == chars && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// A PUT /api/connections body whose hostFeatures object nests `depth` levels.
static std::string hostFeaturesNested(size_t depth) {
    std::string body = "{\"hostFeatures\":";
    for (size_t level = 0; level < depth; ++level) body += "{\"a\":";
    body += "true";
    body.append(depth, '}');
    body += '}';
    return body;
}

static void putPairedDevice(const std::string& id, const std::string& keyHex) {
    PairedDevice d;
    d.id = id;
    d.name = "RouteTester";
    d.lastIP = "127.0.0.1";
    d.pairedAt = "2026-07-16";
    d.sharedKeyHex = keyHex;
    g_configStore->update([&d](Config& cfg) {
        cfg.pairedDevices.push_back(d);
        return true;
    });
}

static std::string storedKeyHex(const std::string& id) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    for (const auto& d : cfg->pairedDevices) {
        if (d.id == id) return std::string(d.sharedKeyHex.view());
    }
    return "";
}

// Returns a 4-digit PIN guaranteed != both live PINs (same construction as the
// platform suites).
static std::string wrongPinFor(const PinSnapshot& s) {
    std::string w(s.currentPin.view());
    for (int step = 1; step <= 2; step++) {
        w[0] = static_cast<char>('0' + ((s.currentPin[0] - '0') + step) % 10);
        if (w != s.previousPin.view()) return w;
    }
    return w;
}

// What the PC answers when it is told to sleep, and how often it was.
static std::atomic<bool> pcWillSleep{true};
static std::atomic<int> sleepsAsked{0};
static bool sleepOfTheTest() {
    ++sleepsAsked;
    return pcWillSleep;
}

static void allowRemoteSleep(bool allow) {
    g_configStore->update([allow](Config& cfg) {
        cfg.allowRemoteSleep = allow;
        return true;
    });
}

int main() {
    return satellite::test::runMain("test_routes_client", []() -> int {
        std::cout << "Running client API route tests...\n\n";

        if (!sodiumInit()) {
            std::cerr << "sodium init failed\n";
            return 1;
        }

        TempHome home;
        g_configStore = std::make_unique<ConfigStore>(Config{}, nullptr);
        g_appRunning = true;
        logWriter().start(std::make_unique<DiscardingLogSink>());

        StubGamepad gamepad;
        StubClient clientPort;
        StubLog log;
        SessionService svc(gamepad, clientPort, log, deriveSessionKey);

        // No controller database: the mirror block below wires its own.
        PinRotation pins;
        satellite::test::LoopbackServer bare;
        RouteServices services{svc, pins};
        services.sleep = &sleepOfTheTest;
        registerClientRoutes(bare.server, services);
        if (!bare.start()) {
            std::cerr << "failed to bind loopback port\n";
            return 1;
        }
        httplib::Client cli = bare.client();

        // Paired identity used throughout.
        const std::string devId = "dev-routes-1";
        uint8_t pairingKey[CRYPTO_KEY_SIZE];
        for (int i = 0; i < CRYPTO_KEY_SIZE; i++) {
            pairingKey[i] = bits::lowByte(0xA0U ^ static_cast<uint32_t>(i));
        }
        putPairedDevice(devId, hexEncode(pairingKey, CRYPTO_KEY_SIZE));
        const std::string proof = computeHmacProof(pairingKey, devId);
        const httplib::Headers auth = {{"X-Device-Id", devId}, {"X-Hmac-Proof", proof}};

        // ---- clientAuthed: terminal-401 machine codes --------------------------
        {
            TEST("PUT /api/connections with no credentials: 401 NOT_PAIRED");
            auto res = cli.Put("/api/connections", "{}", "application/json");
            EXPECT(res && res->status == 401);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonStr(j, "error"), std::string("unauthorized"));
                EXPECT_EQ(jsonStr(j, "code"), std::string("NOT_PAIRED"));
            }
        }
        {
            TEST("unknown deviceId: 401 NOT_PAIRED (never BAD_PROOF for strangers)");
            httplib::Headers h = {{"X-Device-Id", "dev-unknown"}, {"X-Hmac-Proof", proof}};
            auto res = cli.Put("/api/connections", h, "{}", "application/json");
            EXPECT(res && res->status == 401);
            if (res) EXPECT_EQ(jsonStr(parseJson(res->body), "code"), std::string("NOT_PAIRED"));
        }
        {
            TEST("known device, malformed proof: 401 BAD_PROOF");
            httplib::Headers h = {{"X-Device-Id", devId}, {"X-Hmac-Proof", "zz-not-hex"}};
            auto res = cli.Put("/api/connections", h, "{}", "application/json");
            EXPECT(res && res->status == 401);
            if (res) EXPECT_EQ(jsonStr(parseJson(res->body), "code"), std::string("BAD_PROOF"));
        }
        {
            TEST("known device, proof of the WRONG key: 401 BAD_PROOF");
            uint8_t otherKey[CRYPTO_KEY_SIZE] = {};
            httplib::Headers h = {{"X-Device-Id", devId},
                                  {"X-Hmac-Proof", computeHmacProof(otherKey, devId)}};
            auto res = cli.Put("/api/connections", h, "{}", "application/json");
            EXPECT(res && res->status == 401);
            if (res) EXPECT_EQ(jsonStr(parseJson(res->body), "code"), std::string("BAD_PROOF"));
        }
        {
            TEST("GET /api/connections/:id is authed too: 401 without credentials");
            auto res = cli.Get("/api/connections/conn_00000000");
            EXPECT(res && res->status == 401);
        }

        // ---- protocol-version negotiation ---------------------------------------
        {
            TEST("PUT /api/connections with an in-range older version: accepted and echoed");
            auto res =
                cli.Put("/api/connections", auth, R"({"protocolVersion":1})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) EXPECT_EQ(jsonInt(parseJson(res->body), "protocolVersion"), 1L);
        }
        {
            TEST("absent protocolVersion reads as 1: accepted, session speaks v1");
            auto res = cli.Put("/api/connections", auth, "{}", "application/json");
            EXPECT(res && res->status == 200);
            if (res) EXPECT_EQ(jsonInt(parseJson(res->body), "protocolVersion"), 1L);
        }
        {
            TEST("PUT /api/connections beyond the range: 409 + supported/supportedMin echo");
            auto res = cli.Put("/api/connections", auth,
                               std::string(R"({"protocolVersion":)") +
                                   std::to_string(PROTOCOL_VERSION + 1) + "}",
                               "application/json");
            EXPECT(res && res->status == 409);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonInt(j, "supported"), static_cast<long>(PROTOCOL_VERSION));
                EXPECT_EQ(jsonInt(j, "supportedMin"), static_cast<long>(PROTOCOL_VERSION_MIN));
            }
        }
        {
            TEST("a protocol-4 offer is accepted and the session settles at 4");
            auto res =
                cli.Put("/api/connections", auth, R"({"protocolVersion":4})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) EXPECT_EQ(jsonInt(parseJson(res->body), "protocolVersion"), 4L);
        }
        {
            TEST("a protocol-3 client keeps working: accepted and settled at 3");
            auto res =
                cli.Put("/api/connections", auth, R"({"protocolVersion":3})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) EXPECT_EQ(jsonInt(parseJson(res->body), "protocolVersion"), 3L);
        }
        {
            TEST("a protocol-5 offer is accepted and the session settles at 5");
            auto res =
                cli.Put("/api/connections", auth, R"({"protocolVersion":5})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) EXPECT_EQ(jsonInt(parseJson(res->body), "protocolVersion"), 5L);
        }
        {
            TEST("a protocol-9 offer gets 409 naming [1, 8]");
            auto res =
                cli.Put("/api/connections", auth, R"({"protocolVersion":9})", "application/json");
            EXPECT(res && res->status == 409);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonInt(j, "supported"), 8L);
                EXPECT_EQ(jsonInt(j, "supportedMin"), 1L);
            }
        }
        {
            TEST("a protocol-6 offer settles at 6 with an 8-byte (16-hex) sessionSalt");
            auto res =
                cli.Put("/api/connections", auth, R"({"protocolVersion":6})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonInt(j, "protocolVersion"), 6L);
                EXPECT(isHex(jsonStr(j, "sessionSalt"), size_t{SESSION_SALT_SIZE} * 2));
            }
        }
        {
            TEST("the current protocolVersion is accepted and echoed");
            const std::string body =
                std::string(R"({"protocolVersion":)") + std::to_string(PROTOCOL_VERSION) + "}";
            auto res = cli.Put("/api/connections", auth, body, "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                EXPECT_EQ(jsonInt(parseJson(res->body), "protocolVersion"),
                          static_cast<long>(PROTOCOL_VERSION));
            }
        }

        // ---- session upsert + reconcile + CRUD ----------------------------------
        std::string connId;
        {
            TEST("authed PUT /api/connections: 200 with token/salt/connectionId");
            // Offers the newest version so the echo pins it; every other body in
            // this file speaks a fixed older version on purpose.
            const std::string body = std::string(R"({
                "protocolVersion": )") +
                                     std::to_string(PROTOCOL_VERSION) + R"(,
                "deviceName": "Route Tester",
                "controllers": [
                    {"ctrlIdx": 0, "type": 0, "caps": {"rumble": true, "analogTriggers": true}},
                    {"ctrlIdx": 1, "type": 1, "caps": {"motion": true, "lightbar": true},
                     "touchpadMode": "ds4"}
                ]
            })";
            auto res = cli.Put("/api/connections", auth, body, "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                connId = jsonStr(j, "connectionId");
                EXPECT_EQ(connId.rfind("conn_", 0), size_t{0});
                EXPECT(isHex(jsonStr(j, "token"), 8));
                EXPECT(isHex(jsonStr(j, "sessionSalt"), size_t{SESSION_SALT_SIZE_V7} * 2));
                EXPECT_EQ(jsonInt(j, "protocolVersion"), static_cast<long>(PROTOCOL_VERSION));
                EXPECT_EQ(jsonInt(j, "maxControllers"), static_cast<long>(MAX_BACKEND_CONTROLLERS));
                EXPECT(j.contains("controllers") && j["controllers"].is_array() &&
                       j["controllers"].size() == 2);
                if (j.contains("controllers") && j["controllers"].size() == 2) {
                    EXPECT_EQ(jsonStr(j["controllers"][0], "result"), std::string("ok"));
                    EXPECT_EQ(jsonInt(j["controllers"][1], "ctrlIdx"), 1L);
                }
                EXPECT(j.contains("hostFeatures"));
                if (j.contains("hostFeatures")) {
                    EXPECT_EQ(jsonBool(j["hostFeatures"]["mouseControl"], "granted"), false);
                }
            }
        }
        std::string firstToken;
        {
            TEST("re-PUT converges in place: same connectionId, rotated token");
            auto res1 = cli.Put("/api/connections", auth,
                                R"({"protocolVersion":2,"controllers":[{"ctrlIdx":0,"type":0}]})",
                                "application/json");
            EXPECT(res1 && res1->status == 200);
            if (res1) firstToken = jsonStr(parseJson(res1->body), "token");
            auto res2 = cli.Put("/api/connections", auth,
                                R"({"protocolVersion":2,"controllers":[{"ctrlIdx":0,"type":0}]})",
                                "application/json");
            EXPECT(res2 && res2->status == 200);
            if (res1 && res2) {
                Json j2 = parseJson(res2->body);
                EXPECT_EQ(jsonStr(j2, "connectionId"), connId);
                EXPECT(jsonStr(j2, "token") != firstToken);
            }
        }
        {
            TEST("a re-PUT from the same address under the same name publishes no new config");
            const std::shared_ptr<const Config> settled = g_configStore->current();
            auto res = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":2,"controllers":[{"ctrlIdx":0,"type":0}]})",
                               "application/json");
            EXPECT(res && res->status == 200);
            EXPECT(g_configStore->current() == settled);
        }
        {
            TEST("a re-PUT under a new name publishes the new name");
            auto res = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":2,"deviceName":"Renamed Tester",
                                   "controllers":[{"ctrlIdx":0,"type":0}]})",
                               "application/json");
            EXPECT(res && res->status == 200);
            PairedDevice stored;
            EXPECT(findPairedDevice(devId, stored));
            EXPECT_EQ(stored.name, std::string("Renamed Tester"));
        }
        {
            TEST("malformed controllers array (missing type): 400");
            auto res = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":2,"controllers":[{"ctrlIdx":0}]})",
                               "application/json");
            EXPECT(res && res->status == 400);
        }
        {
            TEST("PUT /api/connections with a body that is not a JSON object: 400");
            auto res = cli.Put("/api/connections", auth, "{\"controllers\":[", "application/json");
            EXPECT(res && res->status == 400);
        }
        {
            TEST("PUT /api/connections nesting hostFeatures 5000 deep: 400, and the server lives");
            auto res =
                cli.Put("/api/connections", auth, hostFeaturesNested(5000), "application/json");
            EXPECT(res && res->status == 400);
            auto after = cli.Get("/api/server/capabilities");
            EXPECT(after && after->status == 200);
        }
        {
            TEST("auth via body keys (deviceId/hmacProof) works without headers");
            const std::string body = std::string(R"({"protocolVersion":2,"deviceId":")") + devId +
                                     R"(","hmacProof":")" + proof + R"("})";
            auto res = cli.Put("/api/connections", body, "application/json");
            EXPECT(res && res->status == 200);
        }
        {
            TEST("GET /api/connections/:id (reconcile view): applied state echoed");
            auto res = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":2,
                                   "controllers":[{"ctrlIdx":3,"type":1,"caps":{"motion":true},
                                   "touchpadMode":"ds4"}]})",
                               "application/json");
            EXPECT(res && res->status == 200);
            auto view = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view && view->status == 200);
            if (view) {
                Json j = parseJson(view->body);
                EXPECT_EQ(jsonStr(j, "connectionId"), connId);
                EXPECT_EQ(jsonStr(j, "deviceId"), devId);
                EXPECT(j.contains("controllers") && j["controllers"].is_array() &&
                       j["controllers"].size() == 1);
                if (j.contains("controllers") && j["controllers"].size() == 1) {
                    const Json& c = j["controllers"][0];
                    EXPECT_EQ(jsonInt(c, "ctrlIdx"), 3L);
                    EXPECT_EQ(jsonStr(c, "touchpadMode"), std::string("ds4"));
                    EXPECT_EQ(jsonBool(c["caps"], "motion"), true);
                    EXPECT_EQ(jsonBool(c["caps"], "rumble"), false);
                }
            }
        }
        {
            TEST("caps roundtrip: triggerEffects/playerLeds parse and echo in the view");
            auto res = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":2,
                                   "controllers":[{"ctrlIdx":0,"type":2,
                                   "caps":{"rumble":true,"triggerEffects":true,"playerLeds":true}}]})",
                               "application/json");
            EXPECT(res && res->status == 200);
            auto view = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view && view->status == 200);
            if (view) {
                Json j = parseJson(view->body);
                if (j.contains("controllers") && j["controllers"].is_array() &&
                    j["controllers"].size() == 1) {
                    const Json& c = j["controllers"][0];
                    EXPECT_EQ(jsonBool(c["caps"], "triggerEffects"), true);
                    EXPECT_EQ(jsonBool(c["caps"], "playerLeds"), true);
                    EXPECT_EQ(jsonBool(c["caps"], "lightbar"), false);
                } else {
                    EXPECT(false);
                }
            }
            // An absent caps object parses to no caps bits, not an error.
            auto res2 = cli.Put("/api/connections", auth,
                                R"({"protocolVersion":2,"controllers":[{"ctrlIdx":0,"type":0}]})",
                                "application/json");
            EXPECT(res2 && res2->status == 200);
            auto view2 = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view2 && view2->status == 200);
            if (view2) {
                Json j = parseJson(view2->body);
                if (j.contains("controllers") && j["controllers"].is_array() &&
                    j["controllers"].size() == 1) {
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "triggerEffects"), false);
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "playerLeds"), false);
                }
            }
        }
        {
            TEST("caps roundtrip: mic/speaker parse and echo independently in the view");
            // The two audio caps are independent directions (mic = the client
            // sources audio, speaker = the client accepts it), so a descriptor
            // asking for one must not grant the other.
            auto res = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":2,
                                   "controllers":[{"ctrlIdx":0,"type":2,
                                   "caps":{"mic":true,"speaker":false}}]})",
                               "application/json");
            EXPECT(res && res->status == 200);
            auto view = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view && view->status == 200);
            if (view) {
                Json j = parseJson(view->body);
                if (j.contains("controllers") && j["controllers"].is_array() &&
                    j["controllers"].size() == 1) {
                    const Json& c = j["controllers"][0];
                    EXPECT_EQ(jsonBool(c["caps"], "mic"), true);
                    EXPECT_EQ(jsonBool(c["caps"], "speaker"), false);
                    // Neighbouring bits must not be set by the audio pair.
                    EXPECT_EQ(jsonBool(c["caps"], "triggerEffects"), false);
                    EXPECT_EQ(jsonBool(c["caps"], "playerLeds"), false);
                    EXPECT_EQ(jsonBool(c["caps"], "lightbar"), false);
                    EXPECT_EQ(jsonBool(c["caps"], "hapticAudio"), false);
                } else {
                    EXPECT(false);
                }
            }
            auto res2 = cli.Put("/api/connections", auth,
                                R"({"protocolVersion":2,
                                    "controllers":[{"ctrlIdx":0,"type":2,
                                    "caps":{"speaker":true}}]})",
                                "application/json");
            EXPECT(res2 && res2->status == 200);
            auto view2 = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view2 && view2->status == 200);
            if (view2) {
                Json j = parseJson(view2->body);
                if (j.contains("controllers") && j["controllers"].is_array() &&
                    j["controllers"].size() == 1) {
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "mic"), false);
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "speaker"), true);
                } else {
                    EXPECT(false);
                }
            }

            TEST("caps roundtrip: the session view echoes the extendedButtons claim");
            auto res4 = cli.Put("/api/connections", auth,
                                R"({"protocolVersion":4,
                                    "controllers":[{"ctrlIdx":0,"type":0,
                                    "caps":{"extendedButtons":true}}]})",
                                "application/json");
            EXPECT(res4 && res4->status == 200);
            auto view4 = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view4 && view4->status == 200);
            if (view4) {
                Json j = parseJson(view4->body);
                const bool onePad = j.contains("controllers") && j["controllers"].is_array() &&
                                    j["controllers"].size() == 1;
                EXPECT(onePad);
                if (onePad) {
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "extendedButtons"), true);
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "rumble"), false);
                }
            }

            TEST("caps roundtrip: hapticAudio is its own bit, apart from speaker");
            // A client that plays the haptic waveform says so on its own; the
            // speaker lane neither implies nor requires it.
            auto res3 = cli.Put("/api/connections", auth,
                                R"({"protocolVersion":3,
                                    "controllers":[{"ctrlIdx":0,"type":2,
                                    "caps":{"hapticAudio":true,"rumble":true}}]})",
                                "application/json");
            EXPECT(res3 && res3->status == 200);
            auto view3 = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view3 && view3->status == 200);
            if (view3) {
                Json j = parseJson(view3->body);
                if (j.contains("controllers") && j["controllers"].is_array() &&
                    j["controllers"].size() == 1) {
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "hapticAudio"), true);
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "rumble"), true);
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "speaker"), false);
                    EXPECT_EQ(jsonBool(j["controllers"][0]["caps"], "mic"), false);
                } else {
                    EXPECT(false);
                }
            }
        }
        {
            TEST("GET /api/connections/:id for an unknown id: 404");
            auto res = cli.Get("/api/connections/conn_ffffffff", auth);
            EXPECT(res && res->status == 404);
        }
        // ---- GET /api/connections/:id/diagnostics ---------------------------------
        {
            TEST("GET /api/connections/:id/diagnostics without credentials: 401");
            const std::string path = "/api/connections/" + connId + "/diagnostics";
            auto none = cli.Get(path);
            EXPECT(none && none->status == 401);
            if (none) EXPECT_EQ(jsonStr(parseJson(none->body), "code"), std::string("NOT_PAIRED"));

            TEST("GET /api/connections/:id/diagnostics with a proof of the wrong key: 401 "
                 "BAD_PROOF");
            uint8_t otherKey[CRYPTO_KEY_SIZE] = {};
            httplib::Headers wrong = {{"X-Device-Id", devId},
                                      {"X-Hmac-Proof", computeHmacProof(otherKey, devId)}};
            auto bad = cli.Get(path, wrong);
            EXPECT(bad && bad->status == 401);
            if (bad) EXPECT_EQ(jsonStr(parseJson(bad->body), "code"), std::string("BAD_PROOF"));

            TEST("GET /api/connections/:id/diagnostics for an unknown connection: 404");
            auto unknown = cli.Get("/api/connections/conn_ffffffff/diagnostics", auth);
            EXPECT(unknown && unknown->status == 404);

            TEST("GET /api/connections/:id/diagnostics for another device's connection: 404");
            const std::string otherId = "dev-routes-other";
            uint8_t secondKey[CRYPTO_KEY_SIZE];
            for (int i = 0; i < CRYPTO_KEY_SIZE; i++) {
                secondKey[i] = bits::lowByte(0x3CU ^ static_cast<uint32_t>(i));
            }
            putPairedDevice(otherId, hexEncode(secondKey, CRYPTO_KEY_SIZE));
            const httplib::Headers otherAuth = {
                {"X-Device-Id", otherId}, {"X-Hmac-Proof", computeHmacProof(secondKey, otherId)}};
            auto foreign = cli.Get(path, otherAuth);
            EXPECT(foreign && foreign->status == 404);

            TEST("GET /api/connections/:id/diagnostics: the connection's own document");
            auto put = cli.Put("/api/connections", auth,
                               R"({"protocolVersion":4,
                                   "controllers":[{"ctrlIdx":0,"type":2,
                                   "caps":{"rumble":true,"lightbar":true},"touchpadMode":"ds4"}]})",
                               "application/json");
            EXPECT(put && put->status == 200);
            logMsg(LogLevel::INFO, "client", "Session from " + devId + " at 192.168.77.5");
            logMsg(LogLevel::INFO, "client", "Session from " + otherId + " at 192.168.77.9");
            EXPECT(logWriter().flush(LOG_FLUSH_DEADLINE));
            auto diag = cli.Get(path, auth);
            EXPECT(diag && diag->status == 200);
            if (diag) {
                const Json j = parseJson(diag->body);
                EXPECT_EQ(jsonStr(j, "format"), std::string("satellite-connection-diagnostics.v1"));
                EXPECT_EQ(jsonStr(jsonObject(j, "satellite"), "version"),
                          std::string(SATELLITE_VERSION));
                EXPECT_EQ(jsonObject(j, "satellite")["protocol"][1].get<long>(),
                          static_cast<long>(PROTOCOL_VERSION));
                EXPECT(j["backends"].is_array());
                EXPECT_EQ(j["controllers"].size(), size_t{1});
                if (j["controllers"].size() == 1) {
                    const Json& c = j["controllers"][0];
                    EXPECT_EQ(jsonStr(c, "appliedType"), std::string("dualsense"));
                    EXPECT_EQ(jsonStr(c, "requestedType"), std::string("dualsense"));
                    EXPECT_EQ(jsonStr(c, "touchpadMode"), std::string("ds4"));
                    EXPECT(jsonBool(jsonObject(c, "caps"), "lightbar"));
                    EXPECT(jsonObject(c, "input").contains("frames"));
                    EXPECT(jsonObject(c, "output").contains("rumble"));
                }
                EXPECT(jsonObject(j, "grants").contains("controllerAudio"));
                EXPECT_EQ(jsonStr(jsonObject(j, "counters"), "scope"), std::string("process"));
                for (const char* block : {"rx", "tx", "audio", "rejected"}) {
                    EXPECT(jsonObject(j, "counters").contains(block));
                }
                EXPECT(j.contains("controllerDb") && j["log"].is_array());

                TEST("GET /api/connections/:id/diagnostics: its log lines name the requester "
                     "\"this connection\" and nothing about the other client");
                EXPECT(diag->body.find("Session from this connection at x.x.x.x") !=
                       std::string::npos);
                EXPECT(diag->body.find(devId) == std::string::npos);
                EXPECT(diag->body.find("192.168.77.5") == std::string::npos);
                EXPECT(diag->body.find(otherId) == std::string::npos);
                EXPECT(diag->body.find("192.168.77.9") == std::string::npos);
                EXPECT(diag->body.find("RouteTester") == std::string::npos);
            }

            TEST("GET /api/connections/:id/diagnostics: a pairing requester's name, never paired, "
                 "is another client");
            auto ask =
                cli.Post("/api/pair",
                         R"({"deviceId":"dish-canary-stranger","deviceName":"CANARY-STRANGER",
                                    "clientPin":"5150","publicKey":"00"})",
                         "application/json");
            EXPECT(ask && ask->status == 200);
            logMsg(LogLevel::INFO, "client", "Key check for " + devId + " beside CANARY-STRANGER");
            logMsg(LogLevel::INFO, "client", "Key check for " + devId + " from fe80::1%en0");
            g_configStore->update([](Config& cfg) {
                cfg.screenRestoreToken = "canary-restore-token-client-diag";
                return true;
            });
            logMsg(LogLevel::INFO, "client",
                   "Screen restore for " + devId + " token=canary-restore-token-client-diag");
            EXPECT(logWriter().flush(LOG_FLUSH_DEADLINE));
            auto again = cli.Get(path, auth);
            EXPECT(again && again->status == 200);
            if (again) {
                EXPECT(again->body.find("CANARY-STRANGER") == std::string::npos);
                EXPECT(again->body.find("beside another client") != std::string::npos);

                TEST("GET /api/connections/:id/diagnostics: an IPv6 address is masked");
                EXPECT(again->body.find("fe80::1") == std::string::npos);
                EXPECT(again->body.find("en0") == std::string::npos);

                TEST("GET /api/connections/:id/diagnostics: screenRestoreToken is redacted");
                EXPECT(again->body.find("canary-restore-token-client-diag") == std::string::npos);
                EXPECT(again->body.find("token=[redacted]") != std::string::npos);
            }
        }
        {
            TEST("per-slot PUT: full descriptor upsert, path index wins");
            auto res = cli.Put("/api/connections/" + connId + "/controllers/5", auth,
                               R"({"type":0,"caps":{"rumble":true}})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT(j.contains("epoch"));
                EXPECT(j.contains("controller"));
                if (j.contains("controller")) {
                    EXPECT_EQ(jsonInt(j["controller"], "ctrlIdx"), 5L);
                    EXPECT_EQ(jsonStr(j["controller"], "result"), std::string("ok"));
                }
            }
        }
        {
            TEST("per-slot PUT without type: 400");
            auto res = cli.Put("/api/connections/" + connId + "/controllers/5", auth,
                               R"({"caps":{"rumble":true}})", "application/json");
            EXPECT(res && res->status == 400);
        }
        {
            TEST("per-slot PUT carries no version gate: the session already settled it");
            auto res = cli.Put("/api/connections/" + connId + "/controllers/5", auth,
                               R"({"type":0})", "application/json");
            EXPECT(res && res->status == 200);
        }
        {
            TEST("per-slot DELETE removes the slot, session lives on");
            auto res = cli.Delete("/api/connections/" + connId + "/controllers/5", auth);
            EXPECT(res && res->status == 200);
            if (res) EXPECT(jsonBool(parseJson(res->body), "ok"));
            auto view = cli.Get("/api/connections/" + connId, auth);
            EXPECT(view && view->status == 200);
        }
        {
            TEST("per-slot DELETE on an unknown connection: 404");
            auto res = cli.Delete("/api/connections/conn_ffffffff/controllers/0", auth);
            EXPECT(res && res->status == 404);
        }
        {
            TEST("DELETE /api/connections/:id: own-session close, no close-notify");
            int notifiesBefore = clientPort.closeNotifies;
            auto res = cli.Delete("/api/connections/" + connId, auth);
            EXPECT(res && res->status == 200);
            if (res) EXPECT(jsonBool(parseJson(res->body), "ok"));
            EXPECT_EQ(clientPort.closeNotifies, notifiesBefore);

            TEST("DELETE of the already-closed session: 404");
            auto res2 = cli.Delete("/api/connections/" + connId, auth);
            EXPECT(res2 && res2->status == 404);
        }

        // ---- pairing: path A (server PIN) ---------------------------------------
        {
            TEST("POST /api/pair without deviceId: ok:false");
            auto res = cli.Post("/api/pair", R"({"pin":"1234"})", "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "error"), std::string("missing deviceId"));
            }
        }
        {
            TEST("POST /api/pair when window is closed: ok:false invalid/expired");
            auto res = cli.Post("/api/pair",
                                R"({"protocolVersion":2,"deviceId":"dev-a-closed","pin":"1234"})",
                                "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "error"), std::string("invalid or expired PIN"));
            }
            EXPECT_EQ(storedKeyHex("dev-a-closed"), std::string(""));
        }
        {
            TEST("POST /api/pair with a wrong PIN while window is open: 429 pinBurned + backoff");
            pins.openWindow(4);
            std::string wrong = wrongPinFor(pins.snapshot());
            auto res =
                cli.Post("/api/pair",
                         std::string(R"({"protocolVersion":2,"deviceId":"dev-a-wrong","pin":")") +
                             wrong + R"("})",
                         "application/json");
            EXPECT(res && res->status == 429);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "error"), std::string("pinBurned"));
                EXPECT(jsonInt(j, "retryAfterSec") >= 2);
            }
            EXPECT_EQ(storedKeyHex("dev-a-wrong"), std::string(""));
            EXPECT(!pins.isWindowOpen());
            pins.backdateClockForTest(120); // clear backoff for subsequent cases
        }
        std::string pinPairedKeyHex;
        {
            TEST("path A: correct server PIN pairs and returns a random sharedKey");
            pins.openWindow(4);
            std::string pin(pins.snapshot().currentPin.view());
            auto res = cli.Post(
                "/api/pair",
                std::string(R"({"deviceId":"dev-a-pin","deviceName":"PinDev","pin":")") + pin +
                    R"(","protocolVersion":)" + std::to_string(PROTOCOL_VERSION) + "}",
                "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), true);
                EXPECT_EQ(jsonStr(j, "message"), std::string("paired successfully"));
                pinPairedKeyHex = jsonStr(j, "sharedKey");
                EXPECT(isHex(pinPairedKeyHex, 64));
                EXPECT(!j.contains("serverPublicKey"));
                EXPECT_EQ(jsonInt(j, "protocolVersion"), static_cast<long>(PROTOCOL_VERSION));
            }
            EXPECT_EQ(storedKeyHex("dev-a-pin"), pinPairedKeyHex);
        }
        {
            TEST("path A with a client X25519 key: X25519-derived, key never on the wire");
            uint8_t clientPk[32], clientSk[32];
            crypto_kx_keypair(clientPk, clientSk);
            pins.openWindow(4);
            std::string pin(pins.snapshot().currentPin.view());
            auto res =
                cli.Post("/api/pair",
                         std::string(R"({"protocolVersion":2,"deviceId":"dev-a-kx","pin":")") +
                             pin + R"(","publicKey":")" + hexEncode(clientPk, 32) + R"("})",
                         "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), true);
                std::string serverPkHex = jsonStr(j, "serverPublicKey");
                EXPECT(isHex(serverPkHex, 64));
                EXPECT(!j.contains("sharedKey")); // derived: never sent over the wire

                // Client-side derivation must agree with the persisted server key.
                uint8_t serverPk[32], rx[32], tx[32];
                EXPECT(hexDecode(serverPkHex, serverPk, 32));
                EXPECT(crypto_kx_client_session_keys(rx, tx, clientPk, clientSk, serverPk) == 0);
                EXPECT_EQ(storedKeyHex("dev-a-kx"), hexEncode(tx, 32));
            }
        }
        {
            TEST("path A with an unusable client key: rejected, nothing persisted");
            pins.openWindow(4);
            std::string pin(pins.snapshot().currentPin.view());
            auto res =
                cli.Post("/api/pair",
                         std::string(R"({"protocolVersion":2,"deviceId":"dev-a-badkey","pin":")") +
                             pin + R"(","publicKey":"zzzz"})",
                         "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "error"), std::string("invalid public key"));
            }
            EXPECT_EQ(storedKeyHex("dev-a-badkey"), std::string(""));

            TEST("a rejected key does not consume the operator PIN (retry can succeed)");
            EXPECT_EQ(pins.snapshot().currentPin, pin);
            EXPECT(pins.verify(pin)); // still valid; consumed here by the assertion
        }
        {
            TEST("Protocol 7 QR secret pairing derives X25519 key and consumes the window");
            uint8_t clientPk[32], clientSk[32];
            crypto_kx_keypair(clientPk, clientSk);
            const PinSnapshot snap = pins.openWindow(6);
            EXPECT_EQ(snap.qrSecret.size(), size_t{32});
            auto res = cli.Post(
                "/api/pair",
                std::string(R"({"protocolVersion":7,"deviceId":"dev-v7-qr","deviceName":"QR",)"
                            R"("qrSecret":")") +
                    std::string(snap.qrSecret.view()) + R"(","publicKey":")" +
                    hexEncode(clientPk, 32) + R"("})",
                "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), true);
                EXPECT_EQ(jsonInt(j, "protocolVersion"), 7L);
                uint8_t serverPk[32], rx[32], tx[32];
                EXPECT(hexDecode(jsonStr(j, "serverPublicKey"), serverPk, 32));
                EXPECT(crypto_kx_client_session_keys(rx, tx, clientPk, clientSk, serverPk) == 0);
                EXPECT_EQ(storedKeyHex("dev-v7-qr"), hexEncode(tx, 32));
            }
            EXPECT(!pins.isWindowOpen());
        }
        {
            TEST("Protocol 8 SAT-P0-3: strict 2-step SPAKE2+ confirmation (wrong confirm burns "
                 "PIN; valid confirm pairs)");
            const PinSnapshot snap = pins.openWindow(6);
            std::string clientStateHex, msg1Hex;
            EXPECT(pakeSpake2PlusClientInit(snap.currentPin, "", clientStateHex, msg1Hex));
            auto step1 = cli.Post(
                "/api/pair",
                std::string(R"({"protocolVersion":8,"deviceId":"dev-v7-pake","deviceName":"PAKE",)"
                            R"("pake":{"suite":"spake2plus-x25519","msg1":")") +
                    msg1Hex + R"("}})",
                "application/json");
            EXPECT(step1 && step1->status == 200);
            // Step 1 MUST NOT persist the device before client key confirmation!
            EXPECT_EQ(storedKeyHex("dev-v7-pake"), std::string(""));
            if (step1) {
                Json j1 = parseJson(step1->body);
                EXPECT_EQ(jsonBool(j1, "ok"), true);
                EXPECT_EQ(jsonStr(j1, "step"), std::string("confirm"));
                const std::string pakeSid = jsonStr(j1, "pakeSessionId");
                EXPECT(!pakeSid.empty());
                EXPECT(j1.contains("pake"));
                std::string clientDerived, confirmClient;
                EXPECT(pakeSpake2PlusClientFinish(
                    snap.currentPin, "", clientStateHex, jsonStr(j1["pake"], "msg2"),
                    jsonStr(j1["pake"], "confirmServer"), clientDerived, &confirmClient));
                auto step2 = cli.Post(
                    "/api/pair",
                    std::string(
                        R"({"protocolVersion":8,"deviceId":"dev-v7-pake","deviceName":"PAKE",)"
                        R"("pake":{"suite":"spake2plus-x25519","pakeSessionId":")") +
                        pakeSid + R"(","confirmClient":")" + confirmClient + R"("}})",
                    "application/json");
                EXPECT(step2 && step2->status == 200);
                if (step2) {
                    Json j2 = parseJson(step2->body);
                    EXPECT_EQ(jsonBool(j2, "ok"), true);
                    EXPECT_EQ(jsonStr(j2, "message"), std::string("paired successfully"));
                }
                EXPECT_EQ(storedKeyHex("dev-v7-pake"), clientDerived);
            }

            // Wrong Step 2 confirm burns PIN with 429 and leaves PairedStore untouched!
            const PinSnapshot badSnap = pins.openWindow(6);
            std::string badState, badMsg1;
            EXPECT(pakeSpake2PlusClientInit("000000", "", badState, badMsg1));
            auto badStep1 = cli.Post(
                "/api/pair",
                std::string(R"({"protocolVersion":8,"deviceId":"dev-bad-pake","deviceName":"Bad",)"
                            R"("pake":{"suite":"spake2plus-x25519","msg1":")") +
                    badMsg1 + R"("}})",
                "application/json");
            EXPECT(badStep1 && badStep1->status == 200);
            if (badStep1) {
                const std::string badSid = jsonStr(parseJson(badStep1->body), "pakeSessionId");
                auto badStep2 = cli.Post(
                    "/api/pair",
                    std::string(
                        R"({"protocolVersion":8,"deviceId":"dev-bad-pake","deviceName":"Bad",)"
                        R"("pake":{"suite":"spake2plus-x25519","pakeSessionId":")") +
                        badSid + R"(","confirmClient":")" + std::string(64, 'a') + R"("}})",
                    "application/json");
                EXPECT(badStep2 && badStep2->status == 429);
                EXPECT_EQ(storedKeyHex("dev-bad-pake"), std::string(""));
                EXPECT(!pins.isWindowOpen());
                // Expire the 2 s loopback backoff triggered by badStep2 before the subsequent
                // v1 closed-window pairing test on 127.0.0.1.
                pins.backdateClockForTest(120);
            }
        }
        {
            TEST("GET /api/host: compact unauthenticated LAN auto-probe response");
            auto res = cli.Get("/api/host");
            EXPECT(res && res->status == 200);
            if (res) {
                EXPECT(res->body.size() < 600);
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonStr(j, "software"), std::string("satellite"));
                EXPECT_EQ(jsonInt(j, "protocolVersion"), static_cast<long>(PROTOCOL_VERSION));
                EXPECT_EQ(jsonStr(j, "machineId").size(), size_t{32});
                EXPECT(j.contains("gamestreamHost"));
                EXPECT(j.contains("multiStream"));
                EXPECT(j.contains("inputModel"));
            }
        }
        {
            TEST("POST /api/host/sleep: 403 REMOTE_SLEEP_DISABLED when allowRemoteSleep is off");
            auto res = cli.Post("/api/host/sleep", auth, "{}", "application/json");
            EXPECT(res && res->status == 403);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonStr(j, "code"), std::string("REMOTE_SLEEP_DISABLED"));
            }
            EXPECT_EQ(sleepsAsked.load(), 0);

            allowRemoteSleep(true);
            TEST("POST /api/host/sleep: only a paired device is heard");
            auto stranger = cli.Post("/api/host/sleep", "{}", "application/json");
            EXPECT(stranger && stranger->status == 401);
            EXPECT_EQ(sleepsAsked.load(), 0);

            TEST("POST /api/host/sleep: 200 when the PC goes to sleep");
            auto slept = cli.Post("/api/host/sleep", auth, "{}", "application/json");
            EXPECT(slept && slept->status == 200);
            EXPECT_EQ(sleepsAsked.load(), 1);

            TEST("POST /api/host/sleep: 500 when the PC will not");
            pcWillSleep = false;
            auto awake = cli.Post("/api/host/sleep", auth, "{}", "application/json");
            EXPECT(awake && awake->status == 500);
            EXPECT_EQ(sleepsAsked.load(), 2);
            allowRemoteSleep(false);
        }
        {
            TEST("POST /api/pair beyond the range: 409 before any PIN check");
            auto res = cli.Post("/api/pair", R"({"deviceId":"dev-v9","pin":"0000",
                                "protocolVersion":9})",
                                "application/json");
            EXPECT(res && res->status == 409);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonInt(j, "supported"), static_cast<long>(PROTOCOL_VERSION));
            }
        }
        {
            TEST("POST /api/pair from a v1 client is serviced (closed/wrong PIN, not 409)");
            auto res =
                cli.Post("/api/pair", R"({"protocolVersion":1,"deviceId":"dev-v1","pin":"0000"})",
                         "application/json");
            EXPECT(res && res->status == 200);
            if (res) EXPECT_EQ(jsonBool(parseJson(res->body), "ok"), false);
        }

        // ---- pairing: key rotation ----------------------------------------------
        {
            TEST("hmacProof of the current key rotates it (and returns the new one)");
            uint8_t curKey[CRYPTO_KEY_SIZE];
            EXPECT(hexDecode(pinPairedKeyHex, curKey, CRYPTO_KEY_SIZE));
            auto res = cli.Post(
                "/api/pair",
                std::string(R"({"protocolVersion":2,"deviceId":"dev-a-pin","hmacProof":")") +
                    computeHmacProof(curKey, "dev-a-pin") + R"("})",
                "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), true);
                EXPECT_EQ(jsonStr(j, "message"), std::string("key rotated"));
                std::string rotated = jsonStr(j, "sharedKey");
                EXPECT(isHex(rotated, 64));
                EXPECT(rotated != pinPairedKeyHex);
                EXPECT_EQ(storedKeyHex("dev-a-pin"), rotated);
            }
        }
        {
            TEST("a bad rotation proof falls through to the PIN paths (no PIN: fail)");
            uint8_t otherKey[CRYPTO_KEY_SIZE] = {};
            std::string before = storedKeyHex("dev-a-pin");
            auto res = cli.Post(
                "/api/pair",
                std::string(R"({"protocolVersion":2,"deviceId":"dev-a-pin","hmacProof":")") +
                    computeHmacProof(otherKey, "dev-a-pin") + R"("})",
                "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "error"), std::string("invalid or expired PIN"));
            }
            EXPECT_EQ(storedKeyHex("dev-a-pin"), before); // key untouched
        }

        // ---- pairing: path B (dish PIN + poll) -----------------------------------
        {
            TEST("path B: allowed by default when pairing window is closed, still requires "
                 "explicit operator approval");
            resetPairRequestsForTest();
            pins.closeWindow();
            EXPECT(g_configStore->allowReversePairingWhenWindowClosed());
            auto defaultClosedRes =
                cli.Post("/api/pair",
                         R"({"protocolVersion":2,"deviceId":"dev-b-default","deviceName":"B0",
                    "clientPin":"6123"})",
                         "application/json");
            EXPECT(defaultClosedRes && defaultClosedRes->status == 200);
            if (defaultClosedRes) {
                Json j = parseJson(defaultClosedRes->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonBool(j, "pending"), true);
            }
            EXPECT_EQ(storedKeyHex("dev-b-default"), std::string(""));
            auto defaultPoll = cli.Get("/api/pair/status?deviceId=dev-b-default");
            EXPECT(defaultPoll && defaultPoll->status == 200);
            if (defaultPoll) {
                EXPECT_EQ(jsonStr(parseJson(defaultPoll->body), "status"), std::string("pending"));
            }

            TEST("P2-1 path B: rejected with 403 pairingWindowClosed when lockdown toggle is off "
                 "and pairing window is closed");
            g_configStore->update([](Config& cfg) {
                cfg.allowReversePairingWhenWindowClosed = false;
                return true;
            });
            resetPairRequestsForTest();
            pins.closeWindow();
            auto closedRes =
                cli.Post("/api/pair",
                         R"({"protocolVersion":2,"deviceId":"dev-b-closed","deviceName":"B",
                    "clientPin":"7391"})",
                         "application/json");
            EXPECT(closedRes && closedRes->status == 403);
            if (closedRes) {
                Json j = parseJson(closedRes->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "error"), std::string("pairingWindowClosed"));
            }

            TEST("path B: clientPin registers a pending request when window is open even in "
                 "lockdown mode");
            resetPairRequestsForTest();
            (void)pins.openWindow(4);
            auto res = cli.Post("/api/pair",
                                R"({"protocolVersion":2,"deviceId":"dev-b-poll","deviceName":"B",
                                    "clientPin":"7391"})",
                                "application/json");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonBool(j, "pending"), true);
            }
            g_configStore->update([](Config& cfg) {
                cfg.allowReversePairingWhenWindowClosed = true;
                return true;
            });

            TEST("path B: poll reads pending while the operator decides");
            auto poll = cli.Get("/api/pair/status?deviceId=dev-b-poll");
            EXPECT(poll && poll->status == 200);
            if (poll) {
                Json j = parseJson(poll->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "status"), std::string("pending"));
            }

            TEST("path B: operator accept hands the minted key back exactly once");
            EXPECT(confirmPairing("dev-b-poll")); // operator side (dashboard/tray seam)
            auto approved = cli.Get("/api/pair/status?deviceId=dev-b-poll");
            EXPECT(approved && approved->status == 200);
            std::string handedKey;
            if (approved) {
                Json j = parseJson(approved->body);
                EXPECT_EQ(jsonBool(j, "ok"), true);
                EXPECT_EQ(jsonStr(j, "status"), std::string("approved"));
                handedKey = jsonStr(j, "sharedKey");
                EXPECT(isHex(handedKey, 64));
            }
            EXPECT_EQ(storedKeyHex("dev-b-poll"), handedKey);

            TEST("path B: a replayed poll gets none (single-use handback)");
            auto replay = cli.Get("/api/pair/status?deviceId=dev-b-poll");
            EXPECT(replay && replay->status == 200);
            if (replay) {
                Json j = parseJson(replay->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                EXPECT_EQ(jsonStr(j, "status"), std::string("none"));
            }
        }
        {
            TEST("path B: poll after operator deny reads none (deny erases the request)");
            (void)pins.openWindow(4);
            auto res = cli.Post("/api/pair",
                                R"({"protocolVersion":2,"deviceId":"dev-b-deny","deviceName":"B2",
                                    "clientPin":"4185"})",
                                "application/json");
            EXPECT(res && res->status == 200);
            EXPECT(declinePairing("dev-b-deny"));
            auto poll = cli.Get("/api/pair/status?deviceId=dev-b-deny");
            EXPECT(poll && poll->status == 200);
            if (poll) {
                Json j = parseJson(poll->body);
                EXPECT_EQ(jsonBool(j, "ok"), false);
                // Never "denied": PairRequestState::Denied is assigned nowhere.
                EXPECT_EQ(jsonStr(j, "status"), std::string("none"));
            }
            EXPECT_EQ(storedKeyHex("dev-b-deny"), std::string(""));
        }
        {
            TEST("pair status without deviceId: 400");
            auto res = cli.Get("/api/pair/status");
            EXPECT(res && res->status == 400);
        }

        // ---- self-unpair -----------------------------------------------------------
        {
            TEST("DELETE /api/pair without credentials: 401");
            auto res = cli.Delete("/api/pair");
            EXPECT(res && res->status == 401);

            TEST("DELETE /api/pair: authed self-unpair removes the device");
            auto ok = cli.Delete("/api/pair", auth);
            EXPECT(ok && ok->status == 200);
            if (ok) EXPECT(jsonBool(parseJson(ok->body), "ok"));
            EXPECT_EQ(storedKeyHex(devId), std::string(""));

            TEST("after self-unpair the old credentials are terminal: 401 NOT_PAIRED");
            auto rejected = cli.Put("/api/connections", auth, "{}", "application/json");
            EXPECT(rejected && rejected->status == 401);
            if (rejected) {
                EXPECT_EQ(jsonStr(parseJson(rejected->body), "code"), std::string("NOT_PAIRED"));
            }
        }

        // ---- unauthenticated info surface -----------------------------------------
        {
            TEST("GET /api/server/capabilities: open, versioned, backend present");
            auto res = cli.Get("/api/server/capabilities");
            EXPECT(res && res->status == 200);
            if (res) {
                Json j = parseJson(res->body);
                EXPECT_EQ(jsonInt(j, "protocolVersion"), static_cast<long>(PROTOCOL_VERSION));
                EXPECT_EQ(jsonInt(j, "maxControllers"), static_cast<long>(MAX_BACKEND_CONTROLLERS));
                EXPECT(j.contains("backend") && j["backend"].is_object());
                EXPECT(j.contains("backends") && j["backends"].is_array());
                EXPECT(j.contains("host") && j["host"].is_object());
                if (j.contains("backend")) EXPECT(!jsonStr(j["backend"], "id").empty());
            }
        }

        // ---- shutdown guard ---------------------------------------------------------
        {
            TEST("PUT /api/connections while shutting down: 503");
            putPairedDevice(devId, hexEncode(pairingKey, CRYPTO_KEY_SIZE)); // re-pair for auth
            g_appRunning = false;
            auto res = cli.Put("/api/connections", auth, "{}", "application/json");
            EXPECT(res && res->status == 503);
            g_appRunning = true;

            TEST("recovers once running again");
            auto ok =
                cli.Put("/api/connections", auth, R"({"protocolVersion":2})", "application/json");
            EXPECT(ok && ok->status == 200);
        }

        // ---- controller database mirror and the catalog it feeds --------------------
        {
            ControllerDbAdapter dbAdapter(std::string(WEB_DIR) + "/controllers/v1", home.path,
                                          nullptr, nullptr);
            satellite::ControllerDbService controllerDb(dbAdapter, log, *g_configStore);
            EXPECT(controllerDb.load());
            satellite::test::LoopbackServer loaded;
            registerClientRoutes(loaded.server, RouteServices{svc, pins, nullptr, &controllerDb});
            EXPECT(loaded.start());
            httplib::Client loadedCli = loaded.client();
            const std::string shippedManifest = [] {
                std::ifstream f(std::string(WEB_DIR) + "/controllers/v1/manifest.json",
                                std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
            }();

            TEST("GET /api/controllers/v1/manifest.json: the active manifest, byte for byte, "
                 "with an ETag");
            auto manifest = loadedCli.Get("/api/controllers/v1/manifest.json");
            EXPECT(manifest && manifest->status == 200);
            std::string etag;
            if (manifest) {
                EXPECT(manifest->body == shippedManifest);
                etag = manifest->get_header_value("ETag");
                EXPECT(etag.size() == 66 && etag.front() == '"' && etag.back() == '"');
            }

            TEST("GET .../manifest.json with its ETag in If-None-Match: 304");
            auto again = loadedCli.Get("/api/controllers/v1/manifest.json",
                                       httplib::Headers{{"If-None-Match", etag}});
            EXPECT(again && again->status == 304);

            TEST("GET .../controllers.json and .../strings/<locale>.json: served under the "
                 "manifest's digest");
            auto records = loadedCli.Get("/api/controllers/v1/controllers.json");
            EXPECT(records && records->status == 200);
            if (records) {
                satellite::ControllerDbManifest m;
                satellite::parseControllerDbManifest(shippedManifest, m);
                EXPECT_EQ(records->get_header_value("ETag"),
                          "\"" + m.files["controllers.json"].sha256 + "\"");
                EXPECT_EQ(records->body.size(), m.files["controllers.json"].bytes);
            }
            auto de = loadedCli.Get("/api/controllers/v1/strings/de.json");
            EXPECT(de && de->status == 200);
            auto ptBr = loadedCli.Get("/api/controllers/v1/strings/pt-BR.json");
            EXPECT(ptBr && ptBr->status == 200);

            TEST("GET .../strings/<locale>.json for a locale the manifest does not list: 404");
            auto ja = loadedCli.Get("/api/controllers/v1/strings/ja.json");
            EXPECT(ja && ja->status == 404);

            TEST(
                "GET /api/catalog: the ETag names the active dbVersion and emulates comes from it");
            auto catalog = loadedCli.Get("/api/catalog");
            EXPECT(catalog && catalog->status == 200);
            if (catalog) {
                EXPECT(catalog->get_header_value("ETag").find("+db1\"") != std::string::npos);
            }

            // ---- allowMouseControl disabledByHost surface -----------------------
            {
                TEST("PUT/GET /api/connections: allowMouseControl=false returns disabledByHost");
                struct MouseCapableGamepad : StubGamepad {
                    bool supportsRelativeMouse() const override { return true; }
                };
                MouseCapableGamepad mouseGp;
                SessionService mouseSvc(mouseGp, clientPort, log, deriveSessionKey);
                mouseSvc.setAllowMouseControl(false);
                satellite::test::LoopbackServer mouseServer;
                registerClientRoutes(mouseServer.server,
                                     RouteServices{mouseSvc, pins, nullptr, &controllerDb});
                EXPECT(mouseServer.start());
                httplib::Client mouseCli = mouseServer.client();
                auto denyPut =
                    mouseCli.Put("/api/connections", auth,
                                 R"({"protocolVersion":5,"hostFeatures":{"mouseControl":true}})",
                                 "application/json");
                EXPECT(denyPut && denyPut->status == 200);
                std::string denyConnId;
                if (denyPut) {
                    const Json j = parseJson(denyPut->body);
                    denyConnId = jsonStr(j, "connectionId");
                    const Json mc = jsonObject(jsonObject(j, "hostFeatures"), "mouseControl");
                    EXPECT(!jsonBool(mc, "granted", true));
                    EXPECT_EQ(jsonStr(mc, "reason"),
                              std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST));
                }
                auto denyGet = mouseCli.Get("/api/connections/" + denyConnId, auth);
                EXPECT(denyGet && denyGet->status == 200);
                if (denyGet) {
                    const Json mc = jsonObject(jsonObject(parseJson(denyGet->body), "hostFeatures"),
                                               "mouseControl");
                    EXPECT(!jsonBool(mc, "granted", true));
                    EXPECT_EQ(jsonStr(mc, "reason"),
                              std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST));
                }
            }

            // ---- the screen grant ------------------------------------------------
            {
                struct ScreenSwitch {
                    static HostMediaSupport support() { return {true, true, true, true}; }
                    static bool allowed() { return g_configStore->allowScreen(); }
                };
                const auto setAllowScreen = [](bool on) {
                    g_configStore->update([on](Config& cfg) {
                        cfg.allowScreen = on;
                        return true;
                    });
                };
                SessionService screenSvc(gamepad, clientPort, log, deriveSessionKey);
                screenSvc.setScreenHost(
                    {ScreenSwitch::support, ScreenSwitch::allowed, nullptr, nullptr});
                satellite::test::LoopbackServer screenServer;
                registerClientRoutes(screenServer.server,
                                     RouteServices{screenSvc, pins, nullptr, &controllerDb});
                EXPECT(screenServer.start());
                httplib::Client screenCli = screenServer.client();
                const auto put = [&](const char* body) {
                    auto r = screenCli.Put("/api/connections", auth, body, "application/json");
                    EXPECT(r && r->status == 200);
                    return r ? r->body : std::string();
                };
                const auto view = [&](const std::string& id) {
                    auto r = screenCli.Get("/api/connections/" + id, auth);
                    EXPECT(r && r->status == 200);
                    return r ? r->body : std::string();
                };
                const auto has = [](const std::string& text, const char* part) {
                    return text.find(part) != std::string::npos;
                };
                constexpr const char* ONLY_MOUSE =
                    R"("hostFeatures":{"mouseControl":{"granted":false}}})";

                TEST("PUT /api/connections: screen is off by default and says disabledByHost");
                std::string body = put(R"({"protocolVersion":6,"hostFeatures":{"screen":true}})");
                const std::string id = jsonStr(parseJson(body), "connectionId");
                EXPECT(has(body, R"("screen":{"granted":false,"reason":"disabledByHost"})"));

                TEST("GET /api/connections/{id}: the grant as it stands after the switch moves");
                const long epoch = jsonInt(parseJson(body), "epoch");
                setAllowScreen(true);
                screenSvc.notifyScreenPolicyChanged();
                std::string now = view(id);
                EXPECT(has(now, R"("screen":{"granted":true})"));
                EXPECT_EQ(jsonInt(parseJson(now), "epoch"), epoch + 1);
                auto caps = screenCli.Get("/api/server/capabilities");
                EXPECT(caps && has(caps->body, R"("screen":{"supported":true,"available":true)"));
                auto catalog = screenCli.Get("/api/catalog");
                EXPECT(catalog && has(catalog->body, R"("screen":{"supported":true})"));

                TEST("PUT /api/connections: no screen key, or false, is not answered");
                EXPECT(has(put(R"({"protocolVersion":6})"), ONLY_MOUSE));
                EXPECT(has(put(R"({"protocolVersion":6,"hostFeatures":{"screen":false}})"),
                           ONLY_MOUSE));
                EXPECT(has(view(id), ONLY_MOUSE));

                TEST("PUT /api/connections: below protocol 6 the request changes no byte");
                for (int version = 1; version < 6; version++) {
                    const std::string head = R"({"protocolVersion":)" + std::to_string(version);
                    EXPECT(has(put((head + R"(,"hostFeatures":{"screen":true}})").c_str()),
                               ONLY_MOUSE));
                    EXPECT(has(view(id), ONLY_MOUSE));
                }
                setAllowScreen(false);
            }

            // ---- full 15-route Port 9443 privacy canary sweep -------------------
            {
                TEST("privacy canary: none of the 15 client routes or their errors leak peer "
                     "deviceId, deviceName, clientIP, connectionId, or sharedKey");
                const std::string peerActiveId = "canary-peer-active-id-99";
                const std::string peerActiveName = "CANARY-PEER-IPHONE-99";
                const std::string peerActiveIp = "198.51.100.77";
                const std::string peerActiveKey(64, 'a');

                const std::string peerPendingId = "canary-peer-pending-id-88";
                const std::string peerPendingName = "CANARY-PEER-PIXEL-88";
                const std::string peerPendingIp = "198.51.100.88";

                const std::string peerPairedId = "canary-peer-paired-id-77";
                const std::string peerPairedName = "CANARY-PEER-DECK-77";
                const std::string peerPairedIp = "198.51.100.99";
                const std::string peerPairedKey(64, 'b');

                putPairedDevice(peerActiveId, peerActiveKey);
                g_configStore->update([&](Config& cfg) {
                    for (auto& d : cfg.pairedDevices) {
                        if (d.id == peerActiveId) {
                            d.name = peerActiveName;
                            d.lastIP = peerActiveIp;
                        }
                    }
                    PairedDevice p;
                    p.id = peerPairedId;
                    p.name = peerPairedName;
                    p.lastIP = peerPairedIp;
                    p.sharedKeyHex = peerPairedKey;
                    cfg.pairedDevices.push_back(p);
                    return true;
                });
                CryptoKey peerKeyBytes{};
                EXPECT(hexDecode(peerActiveKey, peerKeyBytes.data(), CRYPTO_KEY_SIZE));
                ControllerDescriptor peerPad;
                peerPad.ctrlIdx = 0;
                peerPad.type = CONTROLLER_TYPE_XBOX;
                const auto peerSess = svc.upsertSession(peerActiveId, peerActiveName, peerActiveIp,
                                                        peerKeyBytes, {peerPad}, false);
                EXPECT(peerSess.ok);
                submitPairRequest(peerPendingId, peerPendingName, peerPendingIp, "4821");
                g_seenDevices.note(peerActiveId, peerActiveName);
                g_seenDevices.note(peerPendingId, peerPendingName);
                logMsg(LogLevel::INFO, "client",
                       "Peer canary line: " + peerActiveName + " (" + peerActiveId + ") at " +
                           peerActiveIp + " conn=" + peerSess.connectionId);
                logMsg(LogLevel::INFO, "pairing",
                       "Pending canary: " + peerPendingName + " (" + peerPendingId + ") at " +
                           peerPendingIp);
                logMsg(LogLevel::INFO, "pairing",
                       "Paired canary: " + peerPairedName + " (" + peerPairedId + ") at " +
                           peerPairedIp + " key=" + peerPairedKey);
                EXPECT(logWriter().flush(LOG_FLUSH_DEADLINE));

                // Caller authenticates as devId (freshly re-paired above).
                auto callerPut = loadedCli.Put("/api/connections", auth,
                                               R"({"protocolVersion":5,"deviceName":"CallerPhone",)"
                                               R"("controllers":[{"ctrlIdx":0,"type":0}]})",
                                               "application/json");
                EXPECT(callerPut && callerPut->status == 200);
                const std::string callerConnId =
                    callerPut ? jsonStr(parseJson(callerPut->body), "connectionId") : "";

                const std::vector<std::string> canaries = {
                    peerActiveId,          peerActiveName, peerActiveIp,    peerActiveKey,
                    peerSess.connectionId, peerPendingId,  peerPendingName, peerPendingIp,
                    peerPairedId,          peerPairedName, peerPairedIp,    peerPairedKey,
                };
                auto assertNoLeak = [&](const char* label, const httplib::Result& r) {
                    EXPECT(static_cast<bool>(r));
                    if (!r) return;
                    for (const std::string& needle : canaries) {
                        if (r->body.find(needle) != std::string::npos) {
                            std::cerr << "  LEAK on " << label << " body: " << needle << "\n";
                            EXPECT(false);
                        }
                        for (const auto& [hk, hv] : r->headers) {
                            if (hv.find(needle) != std::string::npos) {
                                std::cerr << "  LEAK on " << label << " header " << hk << ": "
                                          << needle << "\n";
                                EXPECT(false);
                            }
                        }
                    }
                };

                // Sweep all 15 registered routes on Port 9443 + error paths:
                // 1. POST /api/pair (invalid PIN + 409 mismatch)
                assertNoLeak(
                    "1a POST /api/pair bad PIN",
                    loadedCli.Post("/api/pair",
                                   R"({"protocolVersion":5,"deviceId":"probe","pin":"0000"})",
                                   "application/json"));
                assertNoLeak(
                    "1b POST /api/pair 409",
                    loadedCli.Post("/api/pair",
                                   R"({"protocolVersion":99,"deviceId":"probe","pin":"0000"})",
                                   "application/json"));
                // 2. GET /api/pair/status (caller + missing + peer deviceId probe)
                assertNoLeak("2a GET /api/pair/status unknown",
                             loadedCli.Get("/api/pair/status?deviceId=probe-none"));
                assertNoLeak("2b GET /api/pair/status 400", loadedCli.Get("/api/pair/status"));
                assertNoLeak("2c GET /api/pair/status peer pending",
                             loadedCli.Get("/api/pair/status?deviceId=" + peerPendingId));
                // 4. PUT /api/connections (success + unauth 401 + bad body 400)
                assertNoLeak("4a PUT /api/connections ok", callerPut);
                assertNoLeak("4b PUT /api/connections 401",
                             loadedCli.Put("/api/connections", "{}", "application/json"));
                assertNoLeak(
                    "4c PUT /api/connections 400",
                    loadedCli.Put("/api/connections", auth, "not-json", "application/json"));
                // 5. GET /api/connections/:id (own + peer's connId 404)
                assertNoLeak("5a GET /api/connections/own",
                             loadedCli.Get("/api/connections/" + callerConnId, auth));
                assertNoLeak("5b GET /api/connections/peer 404",
                             loadedCli.Get("/api/connections/" + peerSess.connectionId, auth));
                // 7. GET /api/connections/:id/diagnostics (own + peer's connId 404)
                assertNoLeak(
                    "7a GET /api/connections/own/diagnostics",
                    loadedCli.Get("/api/connections/" + callerConnId + "/diagnostics", auth));
                assertNoLeak(
                    "7b GET /api/connections/peer/diagnostics 404",
                    loadedCli.Get("/api/connections/" + peerSess.connectionId + "/diagnostics",
                                  auth));
                // 8. PUT /api/connections/:id/controllers/:idx (own + peer's connId 404)
                assertNoLeak("8a PUT own controller",
                             loadedCli.Put("/api/connections/" + callerConnId + "/controllers/1",
                                           auth, R"({"type":0})", "application/json"));
                assertNoLeak(
                    "8b PUT peer controller 404",
                    loadedCli.Put("/api/connections/" + peerSess.connectionId + "/controllers/0",
                                  auth, R"({"type":0})", "application/json"));
                // 9. DELETE /api/connections/:id/controllers/:idx (own + peer's connId 404)
                assertNoLeak(
                    "9a DELETE own controller",
                    loadedCli.Delete("/api/connections/" + callerConnId + "/controllers/1", auth));
                assertNoLeak(
                    "9b DELETE peer controller 404",
                    loadedCli.Delete("/api/connections/" + peerSess.connectionId + "/controllers/0",
                                     auth));
                // 10. GET /api/server/capabilities
                assertNoLeak("10 GET /api/server/capabilities",
                             loadedCli.Get("/api/server/capabilities"));
                // 11. GET /api/catalog
                assertNoLeak("11 GET /api/catalog", loadedCli.Get("/api/catalog"));
                // 12. GET /api/catalog/images/:slug (valid + 404)
                assertNoLeak("12a GET /api/catalog/images/xbox360",
                             loadedCli.Get("/api/catalog/images/xbox360"));
                assertNoLeak("12b GET /api/catalog/images/nope 404",
                             loadedCli.Get("/api/catalog/images/nope"));
                // 13. GET /api/controllers/v1/manifest.json
                assertNoLeak("13 GET /api/controllers/v1/manifest.json",
                             loadedCli.Get("/api/controllers/v1/manifest.json"));
                // 14. GET /api/controllers/v1/controllers.json
                assertNoLeak("14 GET /api/controllers/v1/controllers.json",
                             loadedCli.Get("/api/controllers/v1/controllers.json"));
                // 15. GET /api/controllers/v1/strings/:locale.json (valid + 404)
                assertNoLeak("15a GET /api/controllers/v1/strings/en.json",
                             loadedCli.Get("/api/controllers/v1/strings/en.json"));
                assertNoLeak("15b GET /api/controllers/v1/strings/zz.json 404",
                             loadedCli.Get("/api/controllers/v1/strings/zz.json"));
                // 6. DELETE /api/connections/:id (peer's connId 404 + own)
                assertNoLeak("6a DELETE peer connection 404",
                             loadedCli.Delete("/api/connections/" + peerSess.connectionId, auth));
                assertNoLeak("6b DELETE own connection",
                             loadedCli.Delete("/api/connections/" + callerConnId, auth));
                // 3. DELETE /api/pair (unauth 401 + own self-unpair)
                assertNoLeak("3a DELETE /api/pair 401", loadedCli.Delete("/api/pair"));
                assertNoLeak("3b DELETE /api/pair own", loadedCli.Delete("/api/pair", auth));

                declinePairing(peerPendingId);
                svc.closeSessionById(peerSess.connectionId, "", CLOSE_REASON_KICKED, false);
            }
        }

        logWriter().stop();
        g_configStore.reset();
        home.cleanup();
        return 0;
    });
}
