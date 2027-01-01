// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/config_json.h"
#include "core/install_defaults.h"

#include <cstdint>
#include <iostream>
#include <string>

#include "test_util.h"

using namespace satellite;

static void test_full_round_trip() {
    TEST("serializeConfig/parseConfigInto: every field survives a round-trip");
    Config in;
    in.udpPort = 11111;
    in.webPort = 22222;
    in.discPort = 44444;
    in.discoveryBroadcastEnabled = false;
    in.autoStart = true;
    in.updateChannel = UPDATE_CHANNEL_PRERELEASE;
    in.autoCheck = false;
    in.autoDownload = true;
    in.autoInstall = true;
    in.updateCheckIntervalHours = 6;
    in.lastCheckEpoch = 1700000000;
    in.lastSeenVersion = "1.2.3";
    in.skipVersion = "1.2.4";
    in.networkInterface = "eth0";
    in.allowPublicNetwork = true;
    in.allowMouseControl = true;
    in.allowKeyboardControl = true;
    in.allowReversePairingWhenWindowClosed = false;
    in.allowScreen = true;
    in.screenPort = 9990;
    in.controllerAudio = false;
    in.installDefaultsStamp = "20261018-1";
    in.controllerAudioMic = false;
    in.controllerAudioSpeaker = false;
    in.controllerAudioHaptics = false;
    in.controllerAudioKeepDefaultDevice = false;
    in.crashReporting = true;

    PairedDevice d0;
    d0.id = "dev-0";
    d0.name = "Living Room";
    d0.lastIP = "192.168.1.50";
    d0.pairedAt = "2026-06-19";
    d0.sharedKeyHex = "abc123def456";
    in.pairedDevices.push_back(d0);

    PairedDevice d1;
    d1.id = "dev-1";
    d1.name = "Office";
    d1.lastIP = "10.0.0.2";
    d1.pairedAt = "2026-06-18";
    d1.sharedKeyHex = "0011223344556677";
    in.pairedDevices.push_back(d1);

    Config out;
    parseConfigInto(serializeConfig(in), out);

    EXPECT_EQ(out.udpPort, in.udpPort);
    EXPECT_EQ(out.webPort, in.webPort);
    EXPECT_EQ(out.discPort, in.discPort);
    EXPECT_EQ(out.discoveryBroadcastEnabled, in.discoveryBroadcastEnabled);
    EXPECT_EQ(out.autoStart, in.autoStart);
    EXPECT_EQ(out.updateChannel, in.updateChannel);
    EXPECT_EQ(out.autoCheck, in.autoCheck);
    EXPECT_EQ(out.autoDownload, in.autoDownload);
    EXPECT_EQ(out.autoInstall, in.autoInstall);
    EXPECT_EQ(out.updateCheckIntervalHours, in.updateCheckIntervalHours);
    EXPECT_EQ(out.lastCheckEpoch, in.lastCheckEpoch);
    EXPECT_EQ(out.lastSeenVersion, in.lastSeenVersion);
    EXPECT_EQ(out.installDefaultsStamp, in.installDefaultsStamp);
    EXPECT_EQ(out.skipVersion, in.skipVersion);
    EXPECT_EQ(out.networkInterface, in.networkInterface);
    EXPECT_EQ(out.allowPublicNetwork, in.allowPublicNetwork);
    EXPECT_EQ(out.allowMouseControl, in.allowMouseControl);
    EXPECT_EQ(out.allowReversePairingWhenWindowClosed, in.allowReversePairingWhenWindowClosed);
    EXPECT_EQ(out.allowScreen, in.allowScreen);
    EXPECT_EQ(out.screenPort, in.screenPort);
    EXPECT_EQ(out.controllerAudio, in.controllerAudio);
    EXPECT_EQ(out.controllerAudioMic, in.controllerAudioMic);
    EXPECT_EQ(out.controllerAudioSpeaker, in.controllerAudioSpeaker);
    EXPECT_EQ(out.controllerAudioHaptics, in.controllerAudioHaptics);
    EXPECT_EQ(out.controllerAudioKeepDefaultDevice, in.controllerAudioKeepDefaultDevice);
    EXPECT_EQ(out.crashReporting, in.crashReporting);

    EXPECT_EQ(out.pairedDevices.size(), in.pairedDevices.size());
    if (out.pairedDevices.size() == 2) {
        EXPECT_EQ(out.pairedDevices[0].id, d0.id);
        EXPECT_EQ(out.pairedDevices[0].name, d0.name);
        EXPECT_EQ(out.pairedDevices[0].lastIP, d0.lastIP);
        EXPECT_EQ(out.pairedDevices[0].pairedAt, d0.pairedAt);
        EXPECT_EQ(out.pairedDevices[0].sharedKeyHex, d0.sharedKeyHex);
        EXPECT_EQ(out.pairedDevices[1].id, d1.id);
        EXPECT_EQ(out.pairedDevices[1].sharedKeyHex, d1.sharedKeyHex);
    }
}

static void test_special_chars_in_name() {
    TEST("device name with quotes/backslash/newline/control byte survives round-trip");
    Config in;
    PairedDevice d;
    d.id = "dev-x";
    d.name = std::string("a\"b\\c\nd\x01"
                         "e");
    d.sharedKeyHex = "deadbeef";
    in.pairedDevices.push_back(d);

    Config out;
    parseConfigInto(serializeConfig(in), out);

    EXPECT_EQ(out.pairedDevices.size(), (size_t)1);
    if (!out.pairedDevices.empty()) { EXPECT_EQ(out.pairedDevices[0].name, d.name); }
}

static void test_what_is_no_settings() {
    TEST("empty, truncated, zeroed and garbage input, another top level, and paired devices that "
         "are "
         "no list: it says that these are no settings, does not throw, and keeps the defaults");
    const Config defaults;

    for (const std::string& bad :
         {std::string(""), std::string("not json"), std::string("{\"udpPort\":"),
          std::string("[1,2,3]"), std::string("12345"), std::string("null"), std::string(64, '\0'),
          std::string(R"({"udpPort":1,"pairedDevices":{"id":"dev-0"}})"),
          std::string(R"({"udpPort":1,"pairedDevices":null})")}) {
        Config cfg;
        bool threw = false;
        try {
            EXPECT(!parseConfigInto(bad, cfg));
        } catch (...) { threw = true; }
        EXPECT(!threw);
        EXPECT_EQ(cfg.udpPort, defaults.udpPort);
        EXPECT_EQ(cfg.autoCheck, defaults.autoCheck);
        EXPECT_EQ(cfg.pairedDevices.size(), (size_t)0);
    }
}

static void test_present_overrides_absent_keeps_default() {
    TEST("present key overrides; absent keys keep struct defaults");
    Config cfg;
    EXPECT(parseConfigInto("{}", cfg));
    EXPECT(parseConfigInto(R"({"udpPort":1234})", cfg));
    EXPECT_EQ(cfg.udpPort, 1234);
    EXPECT(cfg.autoCheck);
    EXPECT(cfg.allowReversePairingWhenWindowClosed);
    EXPECT_EQ(cfg.webPort, DEFAULT_WEB_PORT);
    EXPECT_EQ(cfg.updateChannel, std::string(UPDATE_CHANNEL_STABLE));

    Config toggled;
    parseConfigInto(R"({"allowReversePairingWhenWindowClosed":false})", toggled);
    EXPECT(!toggled.allowReversePairingWhenWindowClosed);
    parseConfigInto(R"({"allowReversePairingWhenWindowClosed":true})", toggled);
    EXPECT(toggled.allowReversePairingWhenWindowClosed);
}

static PairedDevice device(const std::string& id, const std::string& key,
                           DeviceRole role = DeviceRole::Guest) {
    PairedDevice d;
    d.id = id;
    d.name = "Name of " + id;
    d.sharedKeyHex = key;
    d.role = role;
    return d;
}

static void test_with_changes() {
    Config before;
    before.udpPort = 1111;
    before.allowScreen = true;
    before.networkInterface = "eth0";
    before.pairedDevices = {device("stays", "k1"), device("goes", "k2"), device("rekeyed", "k3")};

    TEST("withChanges: nothing changed, so it is the settings that were read, whatever they are");
    Config onto;
    onto.udpPort = 2222;
    onto.pairedDevices = {device("other", "k4")};
    EXPECT(isSameConfig(withChanges(before, before, onto), onto));
    EXPECT(!isSameConfig(before, onto));

    TEST("withChanges: where the file has what it had, the changes are all kept");
    Config now = before;
    now.allowScreen = false;
    now.networkInterface.clear();
    now.pairedDevices = {device("stays", "k1"), device("rekeyed", "k5"), device("new", "k6")};
    EXPECT(isSameConfig(withChanges(before, now, before), now));

    TEST("withChanges: a setting that was changed here wins, and the others are the file's");
    onto = before;
    onto.udpPort = 3333;
    onto.allowScreen = true;
    onto.networkInterface = "wlan0";
    onto.pairedDevices = {device("stays", "k1", DeviceRole::Admin), device("goes", "k2"),
                          device("rekeyed", "k3"), device("theirs", "k7")};
    now = before;
    now.allowScreen = false;
    now.pairedDevices = {device("stays", "k1"), device("rekeyed", "k5"), device("new", "k6")};
    const Config merged = withChanges(before, now, onto);
    EXPECT_EQ(merged.udpPort, 3333);
    EXPECT(!merged.allowScreen);
    EXPECT_EQ(merged.networkInterface, std::string("wlan0"));

    TEST(
        "withChanges: a device that was removed here stays away, one that was paired again has its "
        "new key, and nobody's other device is lost");
    Config wanted = merged;
    wanted.pairedDevices = {device("stays", "k1", DeviceRole::Admin), device("rekeyed", "k5"),
                            device("theirs", "k7"), device("new", "k6")};
    EXPECT(isSameConfig(merged, wanted));
}

static void test_paired_device_missing_id_skipped() {
    TEST("a pairedDevices entry missing id is skipped");
    Config cfg;
    parseConfigInto(R"({"pairedDevices":[{"name":"NoId"},{"id":"keep","name":"Keep"}]})", cfg);
    EXPECT_EQ(cfg.pairedDevices.size(), (size_t)1);
    if (!cfg.pairedDevices.empty()) {
        EXPECT_EQ(cfg.pairedDevices[0].id, std::string("keep"));
        EXPECT_EQ(cfg.pairedDevices[0].name, std::string("Keep"));
    }
}

static void test_shared_key_on_disk_name() {
    TEST("on-disk key is sharedKey mapping to PairedDevice::sharedKeyHex");
    Config in;
    PairedDevice d;
    d.id = "dev-k";
    d.sharedKeyHex = "cafef00d";
    in.pairedDevices.push_back(d);
    const std::string text = serializeConfig(in);
    EXPECT(text.find("\"sharedKey\"") != std::string::npos);
    EXPECT(text.find("\"sharedKeyHex\"") == std::string::npos);

    Config out;
    parseConfigInto(R"({"pairedDevices":[{"id":"dev-k","sharedKey":"cafef00d"}]})", out);
    EXPECT_EQ(out.pairedDevices.size(), (size_t)1);
    if (!out.pairedDevices.empty()) {
        EXPECT_EQ(out.pairedDevices[0].sharedKeyHex, std::string("cafef00d"));
    }
}

// Configs written by pre-protocol-1 builds persisted a "pairPort" key (the
// deleted plaintext pairing listener). The tolerant jsonTry* accessors never
// look for it, so a legacy file must load with every other field intact and
// the unknown key silently ignored — an upgrade must never eat user config.
static void test_legacy_pair_port_key_ignored() {
    TEST("legacy config containing the removed pairPort key still loads");
    Config cfg;
    parseConfigInto(R"({
        "udpPort": 9876,
        "webPort": 9877,
        "pairPort": 9878,
        "discPort": 9879,
        "autoStart": true,
        "networkInterface": "eth0",
        "pairedDevices": [
            {"id": "dev-legacy", "name": "Old Phone", "lastIP": "192.168.1.7",
             "pairedAt": "2025-03-01", "sharedKey": "aa55aa55"}
        ]
    })",
                    cfg);
    EXPECT_EQ(cfg.udpPort, 9876);
    EXPECT_EQ(cfg.webPort, 9877);
    EXPECT_EQ(cfg.discPort, 9879);
    EXPECT_EQ(cfg.autoStart, true);
    EXPECT_EQ(cfg.networkInterface, std::string("eth0"));
    EXPECT_EQ(cfg.pairedDevices.size(), (size_t)1);
    if (!cfg.pairedDevices.empty()) {
        EXPECT_EQ(cfg.pairedDevices[0].id, std::string("dev-legacy"));
        EXPECT_EQ(cfg.pairedDevices[0].sharedKeyHex, std::string("aa55aa55"));
    }

    TEST("re-serializing a migrated legacy config drops the pairPort key");
    EXPECT(serializeConfig(cfg).find("pairPort") == std::string::npos);
}

// Controller audio decides whether a plug installs a kernel USB transport, so
// "absent means default" has to mean the documented default (on) and an
// explicit false has to survive a save/load round-trip. Getting the absent case
// wrong either turns audio off for everyone on upgrade or turns it on for a
// user who switched it off.
// Absent in every config written before the controller database existed,
// which must read as on (the contract's default), while an explicit opt-out
// survives a save and a load.
static void test_controller_db_updates_default_and_persistence() {
    TEST("controllerDbUpdates: absent reads as on");
    Config absent;
    absent.controllerDbUpdates = false;
    satellite::parseConfigInto("{}", absent);
    EXPECT(!absent.controllerDbUpdates);
    Config fresh;
    satellite::parseConfigInto(R"({"udpPort":9876})", fresh);
    EXPECT(fresh.controllerDbUpdates);

    TEST("controllerDbUpdates: an explicit false survives a round-trip");
    Config off;
    off.controllerDbUpdates = false;
    Config out;
    satellite::parseConfigInto(satellite::serializeConfig(off), out);
    EXPECT(!out.controllerDbUpdates);
    EXPECT(satellite::serializeConfig(off).find("\"controllerDbUpdates\": false") !=
           std::string::npos);
}

static void test_allow_mouse_control_default_and_persistence() {
    TEST("D-99 allowMouseControl/allowKeyboardControl: off by default, absent reads off, "
         "unified allowKeyboardAndMouseControl and legacy keys persist");
    EXPECT(!Config{}.allowMouseControl);
    EXPECT(!Config{}.allowKeyboardControl);
    Config legacy;
    parseConfigInto(R"({"udpPort":9876})", legacy);
    EXPECT(!legacy.allowMouseControl);
    EXPECT(!legacy.allowKeyboardControl);

    Config on;
    on.allowMouseControl = true;
    on.allowKeyboardControl = true;
    const std::string text = serializeConfig(on);
    EXPECT(text.find("\"allowMouseControl\": true") != std::string::npos);
    EXPECT(text.find("\"allowKeyboardControl\": true") != std::string::npos);
    Config out;
    parseConfigInto(text, out);
    EXPECT(out.allowMouseControl);
    EXPECT(out.allowKeyboardControl);

    Config unified;
    parseConfigInto(R"({"allowKeyboardAndMouseControl":true})", unified);
    EXPECT(unified.allowMouseControl);
    EXPECT(unified.allowKeyboardControl);

    Config junk;
    parseConfigInto(R"({"allowMouseControl":"yes"})", junk);
    EXPECT(!junk.allowMouseControl);
}

static void test_allow_screen_default_and_persistence() {
    TEST("allowScreen: off by default, absent or wrong-typed reads as off, explicit true persists");
    EXPECT(!Config{}.allowScreen);
    Config legacy;
    parseConfigInto(R"({"udpPort":9876,"allowMouseControl":true})", legacy);
    EXPECT(!legacy.allowScreen);
    Config junk;
    parseConfigInto(R"({"allowScreen":1})", junk);
    EXPECT(!junk.allowScreen);
    Config on;
    on.allowScreen = true;
    Config out;
    parseConfigInto(serializeConfig(on), out);
    EXPECT(out.allowScreen);
}

static void test_screen_restore_token_default_and_persistence() {
    TEST("screenRestoreToken: empty by default, absent reads empty, opaque token round-trips");
    EXPECT(Config{}.screenRestoreToken.empty());
    Config legacy;
    parseConfigInto(R"({"udpPort":9876,"allowScreen":true})", legacy);
    EXPECT(legacy.screenRestoreToken.empty());

    Config in;
    in.screenRestoreToken = "portal-restore-token-opaque-7a9b";
    const std::string text = serializeConfig(in);
    EXPECT(text.find("\"screenRestoreToken\"") != std::string::npos);
    Config out;
    parseConfigInto(text, out);
    EXPECT_EQ(out.screenRestoreToken, in.screenRestoreToken);
}

static int screenPortFrom(const char* text) {
    Config cfg;
    parseConfigInto(text, cfg);
    return cfg.screenPort;
}

static void test_screen_port_loads_and_settles() {
    TEST("screenPort: 9880 by default, a stored one is read, one out of range is not");
    EXPECT_EQ(Config{}.screenPort, 9880);
    EXPECT_EQ(screenPortFrom("{}"), 9880);
    EXPECT_EQ(screenPortFrom(R"({"screenPort":20000})"), 20000);
    EXPECT_EQ(screenPortFrom(R"({"screenPort":80})"), 9880);
    EXPECT_EQ(screenPortFrom(R"({"screenPort":70000})"), 9880);

    TEST("screenPort: a config whose own ports hold it moves the screen port, never the others");
    Config cfg;
    parseConfigInto(R"({"udpPort":9880})", cfg);
    EXPECT_EQ(cfg.udpPort, 9880);
    EXPECT_EQ(cfg.screenPort, 9881);
    EXPECT_EQ(screenPortFrom(R"({"udpPort":9880,"webPort":9881,"discPort":9882})"), 9883);
    EXPECT_EQ(screenPortFrom(R"({"screenPort":9443})"), 9444);
    EXPECT_EQ(screenPortFrom(R"({"screenPort":9878})"), 9880);
    EXPECT_EQ(screenPortFrom(R"({"udpPort":65535,"screenPort":65535})"), 9880);
}

static void test_install_defaults_apply_once_per_stamp() {
    TEST("applyInstallDefaults: no stamp means no change (crashReporting defaults off)");
    Config cfg;
    EXPECT(!satellite::applyInstallDefaults(cfg, satellite::InstallDefaults{}));
    EXPECT(cfg.autoCheck);
    EXPECT(!cfg.crashReporting);

    TEST("applyInstallDefaults: a new stamp applies both choices and is recorded");
    satellite::InstallDefaults d;
    d.stamp = "20261018-1";
    d.autoCheck = false;
    d.crashReporting = true;
    EXPECT(satellite::applyInstallDefaults(cfg, d));
    EXPECT(!cfg.autoCheck);
    EXPECT(cfg.crashReporting);
    EXPECT_EQ(cfg.installDefaultsStamp, std::string("20261018-1"));

    TEST("applyInstallDefaults: the same stamp applies nothing, whatever its values");
    cfg.autoCheck = true;
    d.crashReporting = false;
    EXPECT(!satellite::applyInstallDefaults(cfg, d));
    EXPECT(cfg.autoCheck);
    EXPECT(cfg.crashReporting);

    TEST("applyInstallDefaults: the recorded stamp survives a round-trip");
    Config out;
    satellite::parseConfigInto(satellite::serializeConfig(cfg), out);
    EXPECT_EQ(out.installDefaultsStamp, cfg.installDefaultsStamp);
}

static void test_controller_audio_default_and_persistence() {
    TEST("controllerAudio defaults to on");
    const Config defaults;
    EXPECT(defaults.controllerAudio);

    TEST("a config written before controller audio existed loads as on");
    Config legacy;
    parseConfigInto(R"({"udpPort":9876,"autoStart":true})", legacy);
    EXPECT(legacy.controllerAudio);

    TEST("an explicit false survives serialize -> parse");
    Config off;
    off.controllerAudio = false;
    Config back;
    parseConfigInto(serializeConfig(off), back);
    EXPECT(!back.controllerAudio);

    TEST("an explicit true survives too, and the key is actually written");
    Config on;
    on.controllerAudio = true;
    const std::string text = serializeConfig(on);
    EXPECT(text.find("\"controllerAudio\"") != std::string::npos);
    Config backOn;
    backOn.controllerAudio = false; // start from the opposite value
    parseConfigInto(text, backOn);
    EXPECT(backOn.controllerAudio);

    TEST("a non-boolean value is ignored rather than coerced");
    Config junk;
    parseConfigInto(R"({"controllerAudio":"no"})", junk);
    EXPECT(junk.controllerAudio);
}

// The split adds two keys under the master switch. The dangerous case is
// upgrade: a config written before the split has neither key, and reading
// either as "off" would silently kill a direction the user never turned off.
static void test_controller_audio_split_directions() {
    TEST("both directions default to on");
    const Config defaults;
    EXPECT(defaults.controllerAudioMic);
    EXPECT(defaults.controllerAudioSpeaker);
    EXPECT(defaults.controllerAudioHaptics);

    TEST("a config predating the split loads with both directions on");
    Config legacy;
    parseConfigInto(R"({"udpPort":9876,"controllerAudio":true})", legacy);
    EXPECT(legacy.controllerAudio);
    EXPECT(legacy.controllerAudioMic);
    EXPECT(legacy.controllerAudioSpeaker);
    EXPECT(legacy.controllerAudioHaptics);

    TEST("a config predating the haptics lane loads with haptics on");
    Config preHaptics;
    parseConfigInto(R"({"controllerAudioMic":true,"controllerAudioSpeaker":true})", preHaptics);
    EXPECT(preHaptics.controllerAudioHaptics);

    TEST("the directions are independent of each other");
    Config micOnly;
    parseConfigInto(R"({"controllerAudioSpeaker":false})", micOnly);
    EXPECT(micOnly.controllerAudioMic);
    EXPECT(!micOnly.controllerAudioSpeaker);
    EXPECT(micOnly.controllerAudioHaptics);

    Config noHaptics;
    parseConfigInto(R"({"controllerAudioHaptics":false})", noHaptics);
    EXPECT(noHaptics.controllerAudioMic);
    EXPECT(noHaptics.controllerAudioSpeaker);
    EXPECT(!noHaptics.controllerAudioHaptics);

    Config speakerOnly;
    parseConfigInto(R"({"controllerAudioMic":false})", speakerOnly);
    EXPECT(!speakerOnly.controllerAudioMic);
    EXPECT(speakerOnly.controllerAudioSpeaker);

    TEST("the directions are independent of the master switch");
    Config masterOff;
    parseConfigInto(R"({"controllerAudio":false})", masterOff);
    EXPECT(!masterOff.controllerAudio);
    EXPECT(masterOff.controllerAudioMic);
    EXPECT(masterOff.controllerAudioSpeaker);

    TEST("both keys are actually written, and survive a round-trip");
    Config in;
    in.controllerAudioMic = false;
    in.controllerAudioSpeaker = true;
    const std::string text = serializeConfig(in);
    EXPECT(text.find("\"controllerAudioMic\"") != std::string::npos);
    EXPECT(text.find("\"controllerAudioSpeaker\"") != std::string::npos);
    EXPECT(text.find("\"controllerAudioHaptics\"") != std::string::npos);
    Config out;
    out.controllerAudioMic = true;
    out.controllerAudioSpeaker = false;
    parseConfigInto(text, out);
    EXPECT(!out.controllerAudioMic);
    EXPECT(out.controllerAudioSpeaker);

    TEST("non-boolean values are ignored rather than coerced");
    Config junk;
    parseConfigInto(R"({"controllerAudioMic":"no","controllerAudioSpeaker":0})", junk);
    EXPECT(junk.controllerAudioMic);
    EXPECT(junk.controllerAudioSpeaker);

    TEST("keeping the default playback device defaults to on");
    EXPECT(Config{}.controllerAudioKeepDefaultDevice);

    TEST("a config predating the guard loads with it on");
    Config preGuard;
    parseConfigInto(R"({"controllerAudio":true,"controllerAudioMic":false})", preGuard);
    EXPECT(preGuard.controllerAudioKeepDefaultDevice);

    TEST("an explicit opt-out survives a round-trip and is written");
    Config optOut;
    optOut.controllerAudioKeepDefaultDevice = false;
    const std::string guardText = serializeConfig(optOut);
    EXPECT(guardText.find("\"controllerAudioKeepDefaultDevice\"") != std::string::npos);
    Config guardBack;
    parseConfigInto(guardText, guardBack);
    EXPECT(!guardBack.controllerAudioKeepDefaultDevice);

    TEST("the guard is independent of the direction switches");
    Config mix;
    parseConfigInto(R"({"controllerAudioKeepDefaultDevice":false})", mix);
    EXPECT(!mix.controllerAudioKeepDefaultDevice);
    EXPECT(mix.controllerAudioMic);
    EXPECT(mix.controllerAudioSpeaker);
    EXPECT(mix.controllerAudio);
}

static void test_last_check_epoch_64bit() {
    TEST("lastCheckEpoch round-trips a value larger than 2^31 (not truncated)");
    Config in;
    in.lastCheckEpoch = (int64_t)5000000000LL;
    Config out;
    parseConfigInto(serializeConfig(in), out);
    EXPECT_EQ(out.lastCheckEpoch, (int64_t)5000000000LL);

    Config direct;
    parseConfigInto(R"({"lastCheckEpoch":5000000000})", direct);
    EXPECT_EQ(direct.lastCheckEpoch, (int64_t)5000000000LL);
}

static void test_d95_screen_strategy_fields() {
    TEST("D-95 screen strategy fields: backward-compatible defaults, round-trip, and strict enum "
         "validation");
    const Config defaults;
    EXPECT_EQ(defaults.screenDisplayStrategy, std::string("auto"));
    EXPECT(defaults.screenMatchClientMode);
    EXPECT_EQ(defaults.screenRefreshMultiplier, std::string("2x"));
    EXPECT(!defaults.screenBlankPhysicalMonitors);
    EXPECT_EQ(defaults.screenHdrMode, std::string("auto"));
    EXPECT(defaults.screenPhysicalDisplayId.empty());
    EXPECT_EQ(defaults.screenSoundStrategy, std::string("auto"));

    Config legacy;
    parseConfigInto(R"({"udpPort":9876,"allowScreen":true})", legacy);
    EXPECT_EQ(legacy.screenDisplayStrategy, std::string("auto"));
    EXPECT(legacy.screenMatchClientMode);
    EXPECT_EQ(legacy.screenRefreshMultiplier, std::string("2x"));
    EXPECT(!legacy.screenBlankPhysicalMonitors);
    EXPECT_EQ(legacy.screenHdrMode, std::string("auto"));
    EXPECT(legacy.screenPhysicalDisplayId.empty());
    EXPECT_EQ(legacy.screenSoundStrategy, std::string("auto"));

    Config custom;
    custom.screenDisplayStrategy = "virtual_driver_encode";
    custom.screenMatchClientMode = false;
    custom.screenRefreshMultiplier = "4x";
    custom.screenBlankPhysicalMonitors = true;
    custom.screenHdrMode = "hdr10";
    custom.screenPhysicalDisplayId = "DISPLAY2";
    custom.screenSoundStrategy = "virtual_sink";
    Config back;
    parseConfigInto(serializeConfig(custom), back);
    EXPECT_EQ(back.screenDisplayStrategy, custom.screenDisplayStrategy);
    EXPECT_EQ(back.screenMatchClientMode, custom.screenMatchClientMode);
    EXPECT_EQ(back.screenRefreshMultiplier, custom.screenRefreshMultiplier);
    EXPECT_EQ(back.screenBlankPhysicalMonitors, custom.screenBlankPhysicalMonitors);
    EXPECT_EQ(back.screenHdrMode, custom.screenHdrMode);
    EXPECT_EQ(back.screenPhysicalDisplayId, custom.screenPhysicalDisplayId);
    EXPECT_EQ(back.screenSoundStrategy, custom.screenSoundStrategy);

    Config invalid;
    parseConfigInto(R"({"screenDisplayStrategy":"bogus","screenRefreshMultiplier":"99x",)"
                    R"("screenHdrMode":"vivid","screenSoundStrategy":"unknown"})",
                    invalid);
    EXPECT_EQ(invalid.screenDisplayStrategy, std::string("auto"));
    EXPECT_EQ(invalid.screenRefreshMultiplier, std::string("2x"));
    EXPECT_EQ(invalid.screenHdrMode, std::string("auto"));
    EXPECT_EQ(invalid.screenSoundStrategy, std::string("auto"));
}

int main() {
    return satellite::test::runMain("config_json", [] {
        test_full_round_trip();
        test_special_chars_in_name();
        test_what_is_no_settings();
        test_with_changes();
        test_present_overrides_absent_keeps_default();
        test_paired_device_missing_id_skipped();
        test_shared_key_on_disk_name();
        test_legacy_pair_port_key_ignored();
        test_controller_audio_default_and_persistence();
        test_install_defaults_apply_once_per_stamp();
        test_controller_audio_split_directions();
        test_last_check_epoch_64bit();
        test_controller_db_updates_default_and_persistence();
        test_allow_mouse_control_default_and_persistence();
        test_allow_screen_default_and_persistence();
        test_screen_restore_token_default_and_persistence();
        test_screen_port_loads_and_settles();
        test_d95_screen_strategy_fields();
    });
}
