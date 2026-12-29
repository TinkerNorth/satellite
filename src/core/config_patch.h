// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/config_ports.h"
#include "core/json.h"
#include "core/screen/display_strategy_policy.h"
#include "core/types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace satellite {

// Why a port was not taken into the settings.
enum class PortRefusal : uint8_t {
    OutOfRange,   // outside the unprivileged range
    OwnPort,      // another of Satellite's
    OtherProgram, // another program holds it
};

// What the dashboard finds its words by.
constexpr const char* refusalName(const std::optional<PortRefusal>& refusal) noexcept {
    if (!refusal) return "";
    switch (*refusal) {
    case PortRefusal::OutOfRange:
        return "outOfRange";
    case PortRefusal::OwnPort:
        return "ownPort";
    case PortRefusal::OtherProgram:
        return "otherProgram";
    }
    return "";
}

struct ConfigPatchOutcome {
    std::optional<PortRefusal> udpPort{};
    std::optional<PortRefusal> screenPort{};
    bool screenDisplayStrategyRejected = false;
    bool screenRefreshMultiplierRejected = false;
    bool screenHdrModeRejected = false;
    bool screenSoundStrategyRejected = false;
};

// Whether another program holds a port. Asked only of one that the rules allow and
// that is neither of the two in the settings.
using PortIsHeld = std::function<bool(long port)>;

inline std::optional<PortRefusal> refusalOf(const Config& cfg, long port, bool isReserved,
                                            const PortIsHeld& isHeld) {
    if (!isUnprivilegedPort(port)) return PortRefusal::OutOfRange;
    if (isReserved) return PortRefusal::OwnPort;
    if (port == cfg.udpPort || port == cfg.screenPort || !isHeld) return std::nullopt;
    return isHeld(port) ? std::optional(PortRefusal::OtherProgram) : std::nullopt;
}

// The two ports together, so one POST can swap them. A pair that ends up on one
// number keeps the stored screen port first, then the stored UDP port.
inline void applyPortPatch(const Json& body, Config& cfg, const PortIsHeld& isHeld,
                           ConfigPatchOutcome& out) {
    long udp = cfg.udpPort;
    long screen = cfg.screenPort;
    long port = 0;
    if (jsonTryInt(body, "udpPort", port)) {
        out.udpPort = refusalOf(cfg, port, port == MDNS_PORT, isHeld);
        if (!out.udpPort) udp = port;
    }
    if (jsonTryInt(body, "screenPort", port)) {
        out.screenPort = refusalOf(cfg, port, isPortReservedFromScreen(cfg, port), isHeld);
        if (!out.screenPort) screen = port;
    }
    if (udp == screen && screen != cfg.screenPort) {
        out.screenPort = PortRefusal::OwnPort;
        screen = cfg.screenPort;
    }
    if (udp == screen && udp != cfg.udpPort) {
        out.udpPort = PortRefusal::OwnPort;
        udp = cfg.udpPort;
    }
    cfg.udpPort = static_cast<int>(udp);
    cfg.screenPort = static_cast<int>(screen);
}

// The admin form's POST body applied to `cfg`. Every key is present-only, so
// a partial POST leaves what it does not name untouched; the caller echoes the
// port in force, which after a rejection is the one that was already stored.
inline ConfigPatchOutcome applyConfigPatch(const Json& body, Config& cfg,
                                           const PortIsHeld& isHeld = {}) {
    ConfigPatchOutcome out;

    applyPortPatch(body, cfg, isHeld, out);

    bool flag = false;
    if (jsonTryBool(body, "autoStart", flag)) cfg.autoStart = flag;
    if (jsonTryBool(body, "allowKeyboardAndMouseControl", flag)) {
        cfg.allowMouseControl = flag;
        cfg.allowKeyboardControl = flag;
    }
    if (jsonTryBool(body, "allowMouseControl", flag)) cfg.allowMouseControl = flag;
    if (jsonTryBool(body, "allowKeyboardControl", flag)) cfg.allowKeyboardControl = flag;
    if (jsonTryBool(body, "allowClipboardSync", flag)) cfg.allowClipboardSync = flag;
    if (jsonTryBool(body, "allowRemoteSleep", flag)) cfg.allowRemoteSleep = flag;
    if (jsonTryBool(body, "discoverLocalGames", flag)) cfg.discoverLocalGames = flag;
    if (body.contains("onGameExit")) {
        const std::string oge = jsonStr(body, "onGameExit");
        if (oge == "stop" || oge == "desktop" || oge == "launcher") cfg.onGameExit = oge;
    }
    if (body.contains("sessionMode")) {
        const std::string sm = jsonStr(body, "sessionMode");
        if (sm == "auto" || sm == "game" || sm == "desktop") cfg.sessionMode = sm;
    }
    if (jsonTryBool(body, "gamestreamHost", flag)) cfg.gamestreamHost = flag;
    {
        long gsPort = 0;
        if (jsonTryInt(body, "gamestreamHttpPort", gsPort) && isUnprivilegedPort(gsPort)) {
            cfg.gamestreamHttpPort = static_cast<int>(gsPort);
        }
    }
    if (jsonTryBool(body, "gamestreamAllowDoubleRefresh", flag)) {
        cfg.gamestreamAllowDoubleRefresh = flag;
    }
    if (jsonTryBool(body, "allowScreen", flag)) cfg.allowScreen = flag;
    if (body.contains("screenDisplayStrategy")) {
        if (const auto parsed =
                screen::parseDisplayStrategy(jsonStr(body, "screenDisplayStrategy"))) {
            cfg.screenDisplayStrategy = screen::displayStrategyName(*parsed);
        } else {
            out.screenDisplayStrategyRejected = true;
        }
    }
    if (jsonTryBool(body, "screenMatchClientMode", flag)) cfg.screenMatchClientMode = flag;
    if (body.contains("screenRefreshMultiplier")) {
        if (const auto parsed =
                screen::parseRefreshMultiplier(jsonStr(body, "screenRefreshMultiplier"))) {
            cfg.screenRefreshMultiplier = screen::refreshMultiplierName(*parsed);
        } else {
            out.screenRefreshMultiplierRejected = true;
        }
    }
    if (jsonTryBool(body, "screenBlankPhysicalMonitors", flag)) {
        cfg.screenBlankPhysicalMonitors = flag;
    }
    if (body.contains("screenHdrMode")) {
        if (const auto parsed = screen::parseHdrMode(jsonStr(body, "screenHdrMode"))) {
            cfg.screenHdrMode = screen::hdrModeName(*parsed);
        } else {
            out.screenHdrModeRejected = true;
        }
    }
    if (body.contains("screenPhysicalDisplayId")) {
        if (body["screenPhysicalDisplayId"].is_string()) {
            cfg.screenPhysicalDisplayId = jsonStr(body, "screenPhysicalDisplayId");
        } else if (body["screenPhysicalDisplayId"].is_null()) {
            cfg.screenPhysicalDisplayId.clear();
        }
    }
    if (body.contains("screenSoundStrategy")) {
        if (const auto parsed = screen::parseSoundStrategy(jsonStr(body, "screenSoundStrategy"))) {
            cfg.screenSoundStrategy = screen::soundStrategyName(*parsed);
        } else {
            out.screenSoundStrategyRejected = true;
        }
    }
    {
        long maxVd = 0;
        if (jsonTryInt(body, "maxVirtualDisplays", maxVd) && maxVd >= 1 && maxVd <= 8) {
            cfg.maxVirtualDisplays = static_cast<uint32_t>(maxVd);
        }
    }
    if (jsonTryBool(body, "autoApproveGuestGamepad", flag)) cfg.autoApproveGuestGamepad = flag;
    if (jsonTryBool(body, "allowReversePairingWhenWindowClosed", flag)) {
        cfg.allowReversePairingWhenWindowClosed = flag;
    }
    // Present-only so a partial POST cannot silently flip discovery off.
    if (jsonTryBool(body, "discoveryBroadcastEnabled", flag)) cfg.discoveryBroadcastEnabled = flag;
    // Takes effect on the next controller plug: an audio persona already
    // materialized keeps its endpoints until the pad is replugged, so the
    // toggle never yanks a live stream.
    if (jsonTryBool(body, "controllerAudio", flag)) cfg.controllerAudio = flag;
    // The directions gate the wire, not the persona, so unlike the master
    // switch these DO reach a stream already running.
    if (jsonTryBool(body, "controllerAudioMic", flag)) cfg.controllerAudioMic = flag;
    if (jsonTryBool(body, "controllerAudioSpeaker", flag)) cfg.controllerAudioSpeaker = flag;
    if (jsonTryBool(body, "controllerAudioHaptics", flag)) cfg.controllerAudioHaptics = flag;
    if (jsonTryBool(body, "controllerAudioKeepDefaultDevice", flag)) {
        cfg.controllerAudioKeepDefaultDevice = flag;
    }
    // Consent reaches the SDK now rather than at the next restart, because
    // withdrawing it has to stop the very next crash from being sent.
    if (jsonTryBool(body, "crashReporting", flag)) cfg.crashReporting = flag;
    if (jsonTryBool(body, "controllerDbUpdates", flag)) cfg.controllerDbUpdates = flag;
    if (body.contains("networkInterface")) {
        cfg.networkInterface = jsonStr(body, "networkInterface");
    }
    return out;
}

inline const char* boolWord(bool value) { return value ? "true" : "false"; }

// The one line the log keeps of an accepted patch: the settings in force after
// it, and whether a port was refused on the way.
inline std::string configPatchLogLine(const Config& cfg, const ConfigPatchOutcome& outcome) {
    std::string line = "Config updated: udpPort=" + std::to_string(cfg.udpPort);
    line += std::string(" autoStart=") + boolWord(cfg.autoStart);
    line += std::string(" allowMouseControl=") + boolWord(cfg.allowMouseControl);
    line += std::string(" allowScreen=") + boolWord(cfg.allowScreen);
    line += " screenPort=" + std::to_string(cfg.screenPort);
    line += " screenDisplayStrategy=" + cfg.screenDisplayStrategy;
    line += std::string(" screenMatchClientMode=") + boolWord(cfg.screenMatchClientMode);
    line += " screenRefreshMultiplier=" + cfg.screenRefreshMultiplier;
    line +=
        std::string(" screenBlankPhysicalMonitors=") + boolWord(cfg.screenBlankPhysicalMonitors);
    line += " screenHdrMode=" + cfg.screenHdrMode;
    line += " screenSoundStrategy=" + cfg.screenSoundStrategy;
    line += std::string(" broadcast=") + boolWord(cfg.discoveryBroadcastEnabled);
    line += std::string(" controllerAudio=") + boolWord(cfg.controllerAudio);
    line += std::string(" mic=") + boolWord(cfg.controllerAudioMic);
    line += std::string(" speaker=") + boolWord(cfg.controllerAudioSpeaker);
    line += std::string(" haptics=") + boolWord(cfg.controllerAudioHaptics);
    line += std::string(" controllerDbUpdates=") + boolWord(cfg.controllerDbUpdates);
    if (outcome.udpPort) line += " (udpPort refused, ignored)";
    if (outcome.screenPort) line += " (screenPort refused, ignored)";
    if (outcome.screenDisplayStrategyRejected) {
        line += " (screenDisplayStrategy refused, ignored)";
    }
    if (outcome.screenRefreshMultiplierRejected) {
        line += " (screenRefreshMultiplier refused, ignored)";
    }
    if (outcome.screenHdrModeRejected) line += " (screenHdrMode refused, ignored)";
    if (outcome.screenSoundStrategyRejected) line += " (screenSoundStrategy refused, ignored)";
    return line;
}

} // namespace satellite
