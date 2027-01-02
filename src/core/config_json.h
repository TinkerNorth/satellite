// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/config_ports.h"
#include "core/json.h"
#include "core/screen/display_strategy_policy.h"
#include "core/types.h"

#include <string>

namespace satellite {

inline JsonOut serializeConfigObj(const Config& cfg) {
    JsonOut j;
    j["udpPort"] = cfg.udpPort;
    j["webPort"] = cfg.webPort;
    j["discPort"] = cfg.discPort;
    j["discoveryBroadcastEnabled"] = cfg.discoveryBroadcastEnabled;
    j["autoStart"] = cfg.autoStart;
    j["updateChannel"] = cfg.updateChannel;
    j["autoCheck"] = cfg.autoCheck;
    j["autoDownload"] = cfg.autoDownload;
    j["autoInstall"] = cfg.autoInstall;
    j["updateCheckIntervalHours"] = cfg.updateCheckIntervalHours;
    j["lastCheckEpoch"] = cfg.lastCheckEpoch;
    j["controllerDbUpdates"] = cfg.controllerDbUpdates;
    j["lastSeenVersion"] = cfg.lastSeenVersion;
    j["skipVersion"] = cfg.skipVersion;
    j["networkInterface"] = cfg.networkInterface;
    j["allowPublicNetwork"] = cfg.allowPublicNetwork;
    j["allowMouseControl"] = cfg.allowMouseControl;
    j["allowKeyboardControl"] = cfg.allowKeyboardControl;
    j["allowClipboardSync"] = cfg.allowClipboardSync;
    j["allowRemoteSleep"] = cfg.allowRemoteSleep;
    j["discoverLocalGames"] = cfg.discoverLocalGames;
    j["onGameExit"] = cfg.onGameExit;
    j["sessionMode"] = cfg.sessionMode;
    j["gamestreamHost"] = cfg.gamestreamHost;
    j["gamestreamHttpPort"] = cfg.gamestreamHttpPort;
    j["gamestreamAllowDoubleRefresh"] = cfg.gamestreamAllowDoubleRefresh;
    j["allowScreen"] = cfg.allowScreen;
    j["screenPort"] = cfg.screenPort;
    j["screenRestoreToken"] = cfg.screenRestoreToken;
    j["screenDisplayStrategy"] = cfg.screenDisplayStrategy;
    j["screenMatchClientMode"] = cfg.screenMatchClientMode;
    j["screenRefreshMultiplier"] = cfg.screenRefreshMultiplier;
    j["screenBlankPhysicalMonitors"] = cfg.screenBlankPhysicalMonitors;
    j["screenHdrMode"] = cfg.screenHdrMode;
    j["screenPhysicalDisplayId"] = cfg.screenPhysicalDisplayId;
    j["screenSoundStrategy"] = cfg.screenSoundStrategy;
    j["maxVirtualDisplays"] = cfg.maxVirtualDisplays;
    j["autoApproveGuestGamepad"] = cfg.autoApproveGuestGamepad;
    j["allowReversePairingWhenWindowClosed"] = cfg.allowReversePairingWhenWindowClosed;
    j["controllerAudio"] = cfg.controllerAudio;
    j["controllerAudioMic"] = cfg.controllerAudioMic;
    j["controllerAudioSpeaker"] = cfg.controllerAudioSpeaker;
    j["controllerAudioHaptics"] = cfg.controllerAudioHaptics;
    j["controllerAudioKeepDefaultDevice"] = cfg.controllerAudioKeepDefaultDevice;
    j["crashReporting"] = cfg.crashReporting;
    j["installDefaultsStamp"] = cfg.installDefaultsStamp;

    JsonOut devices = JsonOut::array();
    for (const auto& d : cfg.pairedDevices) {
        JsonOut o;
        o["id"] = d.id;
        o["name"] = d.name;
        o["lastIP"] = d.lastIP;
        o["pairedAt"] = d.pairedAt;
        o["sharedKey"] = d.sharedKeyHex.view();
        o["role"] = deviceRoleName(d.role);
        if (!d.formFactor.empty()) o["formFactor"] = d.formFactor;
        if (!d.platform.empty()) o["platform"] = d.platform;
        devices.push_back(std::move(o));
    }
    j["pairedDevices"] = std::move(devices);
    return j;
}

inline std::string serializeConfig(const Config& cfg) {
    return jsonDumpPretty(serializeConfigObj(cfg)) + "\n";
}

// The paired-device list, appended to what `cfg` already holds. An entry
// without an id is skipped: there is nothing to key it by.
inline void parsePairedDevicesInto(const Json& j, Config& cfg) {
    const auto it = j.find("pairedDevices");
    if (it == j.end() || !it->is_array()) return;
    for (const auto& d : *it) {
        if (!d.is_object()) continue;
        PairedDevice dev;
        dev.id = jsonStr(d, "id");
        dev.name = jsonStr(d, "name");
        dev.lastIP = jsonStr(d, "lastIP");
        dev.pairedAt = jsonStr(d, "pairedAt");
        std::string rawKey = jsonStr(d, "sharedKey");
        dev.sharedKeyHex = SecretText::takeAndWipe(rawKey);
        dev.role = parseDeviceRole(jsonStr(d, "role"), DeviceRole::Admin);
        dev.formFactor = jsonStr(d, "formFactor");
        dev.platform = jsonStr(d, "platform");
        if (!dev.id.empty()) cfg.pairedDevices.push_back(dev);
    }
}

// One field per line on purpose: this is the on-disk schema, and it reads
// best as the list it is. Every key is optional; an absent one keeps the
// struct default, which is what lets a config written by an older build load.
// False, and `cfg` as it was, where the text is no settings: then nobody may
// take it for settings without a value, and least of all for no paired devices.
inline bool parseConfigInto(std::string_view text, Config& cfg) {
    Json j;
    if (!jsonParse(text, j) || !j.is_object()) return false;
    const auto devices = j.find("pairedDevices");
    if (devices != j.end() && !devices->is_array()) return false;

    long n = 0;
    // A legacy "pairPort" key (protocol-0 remnant, dropped in protocol 1) may
    // still be present in configs written by old builds; the jsonTry* accessors
    // simply never look for it, so such files keep loading.
    if (jsonTryInt(j, "udpPort", n) && n > 0) cfg.udpPort = static_cast<int>(n);
    if (jsonTryInt(j, "webPort", n) && n > 0) cfg.webPort = static_cast<int>(n);
    if (jsonTryInt(j, "discPort", n) && n > 0) cfg.discPort = static_cast<int>(n);

    bool b = false;
    if (jsonTryBool(j, "discoveryBroadcastEnabled", b)) cfg.discoveryBroadcastEnabled = b;
    cfg.autoStart = jsonBool(j, "autoStart", cfg.autoStart);

    const std::string ch = jsonStr(j, "updateChannel");
    if (!ch.empty()) cfg.updateChannel = ch;
    if (jsonTryBool(j, "autoCheck", b)) cfg.autoCheck = b;
    if (jsonTryBool(j, "autoDownload", b)) cfg.autoDownload = b;
    if (jsonTryBool(j, "autoInstall", b)) cfg.autoInstall = b;
    if (jsonTryInt(j, "updateCheckIntervalHours", n) && n > 0) {
        cfg.updateCheckIntervalHours = static_cast<int>(n);
    }

    int64_t epoch = 0;
    if (jsonTryI64(j, "lastCheckEpoch", epoch) && epoch >= 0) cfg.lastCheckEpoch = epoch;

    // Absent in every config written before the controller database existed;
    // reads as the contract's default (on).
    cfg.controllerDbUpdates = jsonBool(j, "controllerDbUpdates", cfg.controllerDbUpdates);
    cfg.lastSeenVersion = jsonStr(j, "lastSeenVersion");
    cfg.skipVersion = jsonStr(j, "skipVersion");
    cfg.networkInterface = jsonStr(j, "networkInterface");
    cfg.allowPublicNetwork = jsonBool(j, "allowPublicNetwork", cfg.allowPublicNetwork);
    // D-99: accept unified allowKeyboardAndMouseControl plus legacy separate keys.
    if (jsonTryBool(j, "allowKeyboardAndMouseControl", b)) {
        cfg.allowMouseControl = b;
        cfg.allowKeyboardControl = b;
    }
    cfg.allowMouseControl = jsonBool(j, "allowMouseControl", cfg.allowMouseControl);
    cfg.allowKeyboardControl = jsonBool(j, "allowKeyboardControl", cfg.allowKeyboardControl);
    cfg.allowClipboardSync = jsonBool(j, "allowClipboardSync", cfg.allowClipboardSync);
    cfg.allowRemoteSleep = jsonBool(j, "allowRemoteSleep", cfg.allowRemoteSleep);
    cfg.discoverLocalGames = jsonBool(j, "discoverLocalGames", cfg.discoverLocalGames);
    {
        const std::string oge = jsonStr(j, "onGameExit");
        if (oge == "stop" || oge == "desktop" || oge == "launcher") cfg.onGameExit = oge;
        const std::string sm = jsonStr(j, "sessionMode");
        if (sm == "auto" || sm == "game" || sm == "desktop") cfg.sessionMode = sm;
    }
    cfg.gamestreamHost = jsonBool(j, "gamestreamHost", cfg.gamestreamHost);
    if (jsonTryInt(j, "gamestreamHttpPort", n) && isUnprivilegedPort(n)) {
        cfg.gamestreamHttpPort = static_cast<int>(n);
    }
    cfg.gamestreamAllowDoubleRefresh =
        jsonBool(j, "gamestreamAllowDoubleRefresh", cfg.gamestreamAllowDoubleRefresh);
    // Absent in every config written before the PC's screen existed; reads as
    // off, so a pairing made for controllers does not gain it.
    cfg.allowScreen = jsonBool(j, "allowScreen", cfg.allowScreen);
    if (jsonTryInt(j, "screenPort", n) && isUnprivilegedPort(n)) {
        cfg.screenPort = static_cast<int>(n);
    }
    settleScreenPort(cfg);
    cfg.screenRestoreToken = jsonStr(j, "screenRestoreToken");
    if (const auto parsed = screen::parseDisplayStrategy(jsonStr(j, "screenDisplayStrategy"))) {
        cfg.screenDisplayStrategy = screen::displayStrategyName(*parsed);
    }
    cfg.screenMatchClientMode = jsonBool(j, "screenMatchClientMode", cfg.screenMatchClientMode);
    if (const auto parsed = screen::parseRefreshMultiplier(jsonStr(j, "screenRefreshMultiplier"))) {
        cfg.screenRefreshMultiplier = screen::refreshMultiplierName(*parsed);
    }
    cfg.screenBlankPhysicalMonitors =
        jsonBool(j, "screenBlankPhysicalMonitors", cfg.screenBlankPhysicalMonitors);
    if (const auto parsed = screen::parseHdrMode(jsonStr(j, "screenHdrMode"))) {
        cfg.screenHdrMode = screen::hdrModeName(*parsed);
    }
    cfg.screenPhysicalDisplayId = jsonStr(j, "screenPhysicalDisplayId");
    if (const auto parsed = screen::parseSoundStrategy(jsonStr(j, "screenSoundStrategy"))) {
        cfg.screenSoundStrategy = screen::soundStrategyName(*parsed);
    }
    if (jsonTryInt(j, "maxVirtualDisplays", n) && n >= 1 && n <= 8) {
        cfg.maxVirtualDisplays = static_cast<uint32_t>(n);
    }
    cfg.autoApproveGuestGamepad =
        jsonBool(j, "autoApproveGuestGamepad", cfg.autoApproveGuestGamepad);
    cfg.allowReversePairingWhenWindowClosed =
        jsonBool(j, "allowReversePairingWhenWindowClosed", cfg.allowReversePairingWhenWindowClosed);
    // Absent in configs written before controller audio existed, which must
    // read as the default (on) rather than as an explicit opt-out.
    cfg.controllerAudio = jsonBool(j, "controllerAudio", cfg.controllerAudio);
    // Same rule one level down: a config predating the split has neither key
    // and must read as both directions on, which is what the old single
    // switch meant when it was on.
    cfg.controllerAudioMic = jsonBool(j, "controllerAudioMic", cfg.controllerAudioMic);
    cfg.controllerAudioSpeaker = jsonBool(j, "controllerAudioSpeaker", cfg.controllerAudioSpeaker);
    // Absent in every config written before the haptics lane existed; reads as
    // on, since the lane is part of the same endpoint the speaker switch
    // already covered.
    cfg.controllerAudioHaptics = jsonBool(j, "controllerAudioHaptics", cfg.controllerAudioHaptics);
    cfg.controllerAudioKeepDefaultDevice =
        jsonBool(j, "controllerAudioKeepDefaultDevice", cfg.controllerAudioKeepDefaultDevice);
    // Absent in every config written before crash reporting existed; falls
    // back to the struct default (off / opt-in per D-72), matching every Dish
    // client. An explicit true or false is honoured so the choice survives
    // every reload.
    cfg.crashReporting = jsonBool(j, "crashReporting", cfg.crashReporting);
    cfg.installDefaultsStamp = jsonStr(j, "installDefaultsStamp");

    parsePairedDevicesInto(j, cfg);
    return true;
}

inline bool isSameConfig(const Config& a, const Config& b) {
    return serializeConfigObj(a) == serializeConfigObj(b);
}

// What is in `now` and was not in `before`, put into `onto`; what has gone is taken out of it.
inline void putChanges(const JsonOut& before, const JsonOut& now, JsonOut& onto) {
    for (const auto& [key, value] : now.items()) {
        const auto was = before.find(key);
        if (was == before.end() || *was != value) onto[key] = value;
    }
    for (const auto& [key, value] : before.items()) {
        if (!now.contains(key)) onto.erase(key);
    }
}

// The settings `onto`, with all that has changed from `before` to `now` on top: each setting by
// itself, and each paired device.
inline Config withChanges(const Config& before, const Config& now, const Config& onto) {
    const auto takeDevices = [](JsonOut& cfg) {
        JsonOut byId = JsonOut::object();
        for (const JsonOut& device : cfg["pairedDevices"]) {
            byId[device["id"].get<std::string>()] = device;
        }
        cfg.erase("pairedDevices");
        return byId;
    };
    JsonOut was = serializeConfigObj(before);
    JsonOut is = serializeConfigObj(now);
    JsonOut out = serializeConfigObj(onto);
    const JsonOut devicesWere = takeDevices(was);
    const JsonOut devicesAre = takeDevices(is);
    JsonOut devices = takeDevices(out);
    putChanges(was, is, out);
    putChanges(devicesWere, devicesAre, devices);
    out["pairedDevices"] = JsonOut::array();
    for (const auto& [id, device] : devices.items()) out["pairedDevices"].push_back(device);

    Config merged;
    parseConfigInto(jsonDump(out), merged);
    return merged;
}

} // namespace satellite
