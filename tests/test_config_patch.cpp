// SPDX-License-Identifier: LGPL-3.0-or-later
// The admin form's POST /api/config body applied to a Config: every key is
// present-only, the port is refused rather than clamped, and the two keys
// with a platform hook behind them report their presence.
#include "../src/core/config_patch.h"

#include <iostream>
#include <string>

#include "test_util.h"

using satellite::applyConfigPatch;
using satellite::configPatchLogLine;
using satellite::ConfigPatchOutcome;
using satellite::Json;
using satellite::PortRefusal;
using satellite::refusalName;

namespace {

Json body(const std::string& text) {
    Json j;
    satellite::jsonParse(text, j);
    return j;
}

// Every boolean the form can set, with the field it lands in.
struct BoolKey {
    const char* key;
    bool Config::* field;
};
const BoolKey BOOL_KEYS[] = {
    {"autoStart", &Config::autoStart},
    {"allowMouseControl", &Config::allowMouseControl},
    {"allowScreen", &Config::allowScreen},
    {"screenMatchClientMode", &Config::screenMatchClientMode},
    {"screenBlankPhysicalMonitors", &Config::screenBlankPhysicalMonitors},
    {"discoveryBroadcastEnabled", &Config::discoveryBroadcastEnabled},
    {"allowReversePairingWhenWindowClosed", &Config::allowReversePairingWhenWindowClosed},
    {"controllerAudio", &Config::controllerAudio},
    {"controllerAudioMic", &Config::controllerAudioMic},
    {"controllerAudioSpeaker", &Config::controllerAudioSpeaker},
    {"controllerAudioHaptics", &Config::controllerAudioHaptics},
    {"controllerAudioKeepDefaultDevice", &Config::controllerAudioKeepDefaultDevice},
    {"crashReporting", &Config::crashReporting},
    {"controllerDbUpdates", &Config::controllerDbUpdates},
};
constexpr int BOOL_KEY_COUNT = static_cast<int>(sizeof(BOOL_KEYS) / sizeof(BOOL_KEYS[0]));

Config withEveryBool(bool value) {
    Config cfg;
    for (const auto& k : BOOL_KEYS) cfg.*(k.field) = value;
    return cfg;
}

int countTrue(const Config& cfg) {
    int n = 0;
    for (const auto& k : BOOL_KEYS) n += cfg.*(k.field) ? 1 : 0;
    return n;
}

std::string oneKey(const char* key, const char* value) {
    return std::string("{\"") + key + "\":" + value + "}";
}

} // namespace

int main() {
    return satellite::test::runMain("test_config_patch", [] {
        {
            TEST("an empty body changes nothing and rejects nothing");
            Config cfg;
            cfg.udpPort = 4321;
            cfg.networkInterface = "eth9";
            const ConfigPatchOutcome out = applyConfigPatch(body("{}"), cfg);
            EXPECT_EQ(cfg.udpPort, 4321);
            EXPECT_EQ(cfg.networkInterface, std::string("eth9"));
            EXPECT(!out.udpPort && !out.screenPort);
        }
        {
            TEST("udpPort at either end of the unprivileged range is applied");
            Config cfg;
            EXPECT(!applyConfigPatch(body(R"({"udpPort":1024})"), cfg).udpPort);
            EXPECT_EQ(cfg.udpPort, 1024);
            EXPECT(!applyConfigPatch(body(R"({"udpPort":65535})"), cfg).udpPort);
            EXPECT_EQ(cfg.udpPort, 65535);
        }
        {
            TEST("udpPort outside the range is rejected, not clamped, and the stored port stays");
            for (const char* text : {R"({"udpPort":1023})", R"({"udpPort":65536})",
                                     R"({"udpPort":0})", R"({"udpPort":-5})"}) {
                Config cfg;
                cfg.udpPort = 9876;
                EXPECT(applyConfigPatch(body(text), cfg).udpPort == PortRefusal::OutOfRange);
                EXPECT_EQ(cfg.udpPort, 9876);
            }
        }
        {
            TEST("a wrong-typed udpPort is ignored like an absent one");
            Config cfg;
            cfg.udpPort = 9876;
            EXPECT(!applyConfigPatch(body(R"({"udpPort":"1234"})"), cfg).udpPort);
            EXPECT_EQ(cfg.udpPort, 9876);
        }
        {
            TEST("screenPort: in range and free it is applied; out of range it is refused");
            Config cfg;
            EXPECT(!applyConfigPatch(body(R"({"screenPort":1024})"), cfg).screenPort);
            EXPECT_EQ(cfg.screenPort, 1024);
            for (const char* text : {R"({"screenPort":1023})", R"({"screenPort":65536})",
                                     R"({"screenPort":0})", R"({"screenPort":-5})"}) {
                EXPECT(applyConfigPatch(body(text), cfg).screenPort == PortRefusal::OutOfRange);
                EXPECT_EQ(cfg.screenPort, 1024);
            }
            EXPECT(!applyConfigPatch(body(R"({"screenPort":"1234"})"), cfg).screenPort);
            EXPECT_EQ(cfg.screenPort, 1024);
        }
        {
            TEST("screenPort: every port another listener here uses is refused");
            for (const char* port : {"9876", "9877", "9878", "9879", "9443", "5353"}) {
                Config cfg;
                const ConfigPatchOutcome out =
                    applyConfigPatch(body(oneKey("screenPort", port)), cfg);
                EXPECT(out.screenPort == PortRefusal::OwnPort);
                EXPECT_EQ(cfg.screenPort, DEFAULT_SCREEN_PORT);
            }
        }
        {
            TEST("udpPort: the screen port and mDNS's are refused; both may swap in one POST");
            Config cfg;
            for (const char* text : {R"({"udpPort":9880})", R"({"udpPort":5353})"}) {
                EXPECT(applyConfigPatch(body(text), cfg).udpPort == PortRefusal::OwnPort);
                EXPECT_EQ(cfg.udpPort, 9876);
            }
            const ConfigPatchOutcome swap =
                applyConfigPatch(body(R"({"udpPort":9880,"screenPort":9876})"), cfg);
            EXPECT(!swap.udpPort && !swap.screenPort);
            EXPECT_EQ(cfg.udpPort, 9880);
            EXPECT_EQ(cfg.screenPort, 9876);
            const ConfigPatchOutcome same =
                applyConfigPatch(body(R"({"udpPort":7000,"screenPort":7000})"), cfg);
            EXPECT(!same.udpPort && same.screenPort == PortRefusal::OwnPort);
            EXPECT_EQ(cfg.udpPort, 7000);
            EXPECT_EQ(cfg.screenPort, 9876);
        }
        {
            TEST("a port another program holds is refused, whichever it was for");
            Config cfg;
            const auto held = [](long port) { return port == 7000; };
            EXPECT(applyConfigPatch(body(R"({"screenPort":7000})"), cfg, held).screenPort ==
                   PortRefusal::OtherProgram);
            EXPECT(applyConfigPatch(body(R"({"udpPort":7000})"), cfg, held).udpPort ==
                   PortRefusal::OtherProgram);
            EXPECT_EQ(cfg.udpPort, 9876);
            EXPECT_EQ(cfg.screenPort, DEFAULT_SCREEN_PORT);
            EXPECT(!applyConfigPatch(body(R"({"screenPort":7001})"), cfg, held).screenPort);
            EXPECT_EQ(cfg.screenPort, 7001);

            TEST("and nobody is asked about a port the rules refuse, or one of the two in use");
            std::string asked;
            const auto record = [&asked](long port) {
                asked += std::to_string(port) + " ";
                return true;
            };
            for (const char* text : {R"({"screenPort":80})", R"({"screenPort":9877})",
                                     R"({"screenPort":7001,"udpPort":9876})",
                                     R"({"screenPort":9876,"udpPort":7001})"}) {
                applyConfigPatch(body(text), cfg, record);
            }
            EXPECT_EQ(asked, std::string());
        }
        {
            TEST("each refusal has the name the dashboard finds its words by, and none has none");
            EXPECT_EQ(std::string(refusalName(std::nullopt)), std::string());
            EXPECT_EQ(std::string(refusalName(PortRefusal::OutOfRange)), std::string("outOfRange"));
            EXPECT_EQ(std::string(refusalName(PortRefusal::OwnPort)), std::string("ownPort"));
            EXPECT_EQ(std::string(refusalName(PortRefusal::OtherProgram)),
                      std::string("otherProgram"));
        }
        {
            TEST("each boolean key flips only its own field, and only when present");
            for (const auto& k : BOOL_KEYS) {
                Config cfg = withEveryBool(true);
                applyConfigPatch(body(oneKey(k.key, "false")), cfg);
                EXPECT(!(cfg.*(k.field)));
                EXPECT_EQ(countTrue(cfg), BOOL_KEY_COUNT - 1);

                Config back = withEveryBool(false);
                applyConfigPatch(body(oneKey(k.key, "true")), back);
                EXPECT(back.*(k.field));
                EXPECT_EQ(countTrue(back), 1);
            }
        }
        {
            TEST("a wrong-typed boolean is ignored");
            Config cfg = withEveryBool(true);
            applyConfigPatch(body(R"({"autoStart":0,"crashReporting":"no"})"), cfg);
            EXPECT_EQ(countTrue(cfg), BOOL_KEY_COUNT);
        }
        {
            TEST("networkInterface applies when present, an empty string included");
            Config cfg;
            cfg.networkInterface = "eth0";
            applyConfigPatch(body(R"({"networkInterface":"wlan0"})"), cfg);
            EXPECT_EQ(cfg.networkInterface, std::string("wlan0"));
            applyConfigPatch(body(R"({"networkInterface":""})"), cfg);
            EXPECT_EQ(cfg.networkInterface, std::string());
        }
        {
            TEST("keys the form does not own are left alone");
            Config cfg;
            cfg.webPort = 9877;
            cfg.updateChannel = "beta";
            applyConfigPatch(body(R"({"webPort":1,"updateChannel":"stable","pairedDevices":[]})"),
                             cfg);
            EXPECT_EQ(cfg.webPort, 9877);
            EXPECT_EQ(cfg.updateChannel, std::string("beta"));
            EXPECT(cfg.pairedDevices.empty());
        }
        {
            TEST("D-95 screen strategy/enum keys apply valid values and reject unknown ones");
            Config cfg;
            const ConfigPatchOutcome ok = applyConfigPatch(
                body(R"({"screenDisplayStrategy":"virtual_capture","screenRefreshMultiplier":"4x",)"
                     R"("screenHdrMode":"hdr10","screenPhysicalDisplayId":"mon-secret-1",)"
                     R"("screenSoundStrategy":"virtual_sink"})"),
                cfg);
            EXPECT(!ok.screenDisplayStrategyRejected && !ok.screenRefreshMultiplierRejected &&
                   !ok.screenHdrModeRejected && !ok.screenSoundStrategyRejected);
            EXPECT_EQ(cfg.screenDisplayStrategy, std::string("virtual_capture"));
            EXPECT_EQ(cfg.screenRefreshMultiplier, std::string("4x"));
            EXPECT_EQ(cfg.screenHdrMode, std::string("hdr10"));
            EXPECT_EQ(cfg.screenPhysicalDisplayId, std::string("mon-secret-1"));
            EXPECT_EQ(cfg.screenSoundStrategy, std::string("virtual_sink"));

            // Null clears screenPhysicalDisplayId
            applyConfigPatch(body(R"({"screenPhysicalDisplayId":null})"), cfg);
            EXPECT(cfg.screenPhysicalDisplayId.empty());

            // Unknown enum values are rejected without clobbering existing config
            const ConfigPatchOutcome bad = applyConfigPatch(
                body(R"({"screenDisplayStrategy":"nope","screenRefreshMultiplier":"3x",)"
                     R"("screenHdrMode":"dolby","screenSoundStrategy":"speakers"})"),
                cfg);
            EXPECT(bad.screenDisplayStrategyRejected);
            EXPECT(bad.screenRefreshMultiplierRejected);
            EXPECT(bad.screenHdrModeRejected);
            EXPECT(bad.screenSoundStrategyRejected);
            EXPECT_EQ(cfg.screenDisplayStrategy, std::string("virtual_capture"));
            EXPECT_EQ(cfg.screenRefreshMultiplier, std::string("4x"));
            EXPECT_EQ(cfg.screenHdrMode, std::string("hdr10"));
            EXPECT_EQ(cfg.screenSoundStrategy, std::string("virtual_sink"));
        }
        {
            TEST("D-99 unified allowKeyboardAndMouseControl updates both mouse and keyboard gates");
            Config cfg;
            EXPECT(!cfg.allowMouseControl && !cfg.allowKeyboardControl);
            applyConfigPatch(body(R"({"allowKeyboardAndMouseControl":true})"), cfg);
            EXPECT(cfg.allowMouseControl && cfg.allowKeyboardControl);
            applyConfigPatch(body(R"({"allowKeyboardAndMouseControl":false})"), cfg);
            EXPECT(!cfg.allowMouseControl && !cfg.allowKeyboardControl);
            // Legacy per-key overrides still work individually
            applyConfigPatch(body(R"({"allowMouseControl":true})"), cfg);
            EXPECT(cfg.allowMouseControl && !cfg.allowKeyboardControl);
        }
        {
            TEST("the log line names the settings in force, never logs screenPhysicalDisplayId, "
                 "and says when a port or enum was refused");
            Config cfg;
            cfg.udpPort = 9876;
            cfg.autoStart = true;
            cfg.allowMouseControl = false;
            cfg.allowScreen = true;
            cfg.screenPort = 9990;
            cfg.screenPhysicalDisplayId = "CANARY-MONITOR-ID";
            cfg.discoveryBroadcastEnabled = false;
            cfg.controllerAudio = true;
            cfg.controllerAudioMic = false;
            cfg.controllerAudioSpeaker = true;
            cfg.controllerAudioHaptics = false;
            cfg.controllerDbUpdates = false;
            const std::string line = configPatchLogLine(cfg, {});
            EXPECT(line.find("CANARY-MONITOR-ID") == std::string::npos);
            EXPECT_EQ(line, std::string("Config updated: udpPort=9876 autoStart=true "
                                        "allowMouseControl=false allowScreen=true "
                                        "screenPort=9990 screenDisplayStrategy=auto "
                                        "screenMatchClientMode=true screenRefreshMultiplier=2x "
                                        "screenBlankPhysicalMonitors=false screenHdrMode=auto "
                                        "screenSoundStrategy=auto broadcast=false "
                                        "controllerAudio=true mic=false speaker=true haptics=false "
                                        "controllerDbUpdates=false"));
            EXPECT_EQ(configPatchLogLine(cfg, {.udpPort = PortRefusal::OwnPort}),
                      line + " (udpPort refused, ignored)");
            EXPECT_EQ(configPatchLogLine(cfg, {.screenPort = PortRefusal::OtherProgram}),
                      line + " (screenPort refused, ignored)");
            EXPECT_EQ(configPatchLogLine(cfg, {.screenDisplayStrategyRejected = true}),
                      line + " (screenDisplayStrategy refused, ignored)");
        }
    });
}
