// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/file_notice.h"
#include "core/ipv4_util.h"
#include "core/json.h"
#include "core/update_types.h"
#include "core/wire_stats.h"

#include <cstdint>
#include <string>
#include <vector>

namespace satellite {

struct StatusFields {
    bool listening = false;
    uint64_t packets = 0;
    std::string senderIP;
    int udpPort = 0;
    int webPort = 0;
    bool autoStart = false;
    bool allowMouseControl = false;
    bool allowKeyboardControl = false;
    bool allowClipboardSync = false;
    bool allowRemoteSleep = false;
    bool discoverLocalGames = true;
    std::string onGameExit = "desktop";
    std::string sessionMode = "auto";
    bool gamestreamHost = false;
    int gamestreamHttpPort = 47989;
    bool gamestreamAllowDoubleRefresh = true;
    bool allowScreen = false;
    int screenPort = 0;
    // Whether this build can show the screen at all, so the settings page can
    // say what the switch amounts to here.
    bool screenSupported = false;
    // D-95 virtual display, HDR10, blanking & sound strategy preferences.
    std::string screenDisplayStrategy = "auto";
    bool screenMatchClientMode = true;
    std::string screenRefreshMultiplier = "2x";
    bool screenBlankPhysicalMonitors = false;
    std::string screenHdrMode = "auto";
    std::string screenPhysicalDisplayId;
    std::string screenSoundStrategy = "auto";
    bool discoveryBroadcastEnabled = false;
    bool allowReversePairingWhenWindowClosed = true;
    bool controllerAudio = true;
    bool controllerAudioMic = true;
    bool controllerAudioSpeaker = true;
    bool controllerAudioHaptics = true;
    bool controllerAudioKeepDefaultDevice = true;
    // The operator's opt-in, and whether it actually amounts to anything. They
    // differ on every build without a DSN compiled in, and the UI has to say
    // so rather than imply reports are going somewhere they are not.
    bool crashReporting = false;
    bool crashReportingActive = false;
    bool mdnsResponderActive = false;
    bool backendAvailable = false;
    uint64_t submitOk = 0;
    uint64_t submitFail = 0;
    uint64_t lastLoopUs = 0;
    uint64_t maxLoopUs = 0;
    uint64_t decryptFail = 0;
    uint64_t replayDrop = 0;
    uint64_t logSeq = 0;
    uint64_t peakLoopUs = 0;
    bool clientApiListening = false;
    bool uiAccess = false;
    int connections = 0;
    int controllers = 0;
    int maxControllers = 0;
    RxCounts rx;
    TxCounts tx;
    AudioStreamCounts audio;
    PointerCounts pointer;
    uint64_t authNotPaired = 0;
    uint64_t authBadProof = 0;
    uint64_t sessionsReaped = 0;
    JsonOut backend;
    std::vector<FileNotice> files;
    JsonOut screen; // the media lane's counters; null where nothing can show it
};

inline JsonOut fileNoticesJson(const std::vector<FileNotice>& notices) {
    JsonOut out = JsonOut::array();
    for (const FileNotice& notice : notices) {
        JsonOut j;
        j["trouble"] = rowOf(notice.trouble).name;
        j["lasts"] = rowOf(notice.trouble).lasts;
        j["path"] = notice.path;
        out.push_back(std::move(j));
    }
    return out;
}

inline std::string buildStatusJson(const StatusFields& f) {
    JsonOut j;
    j["listening"] = f.listening;
    j["packets"] = f.packets;
    j["senderIP"] = f.senderIP;
    j["udpPort"] = f.udpPort;
    j["webPort"] = f.webPort;
    j["autoStart"] = f.autoStart;
    j["allowMouseControl"] = f.allowMouseControl;
    j["allowKeyboardControl"] = f.allowKeyboardControl;
    j["allowClipboardSync"] = f.allowClipboardSync;
    j["allowRemoteSleep"] = f.allowRemoteSleep;
    j["discoverLocalGames"] = f.discoverLocalGames;
    j["onGameExit"] = f.onGameExit;
    j["sessionMode"] = f.sessionMode;
    j["gamestreamHost"] = f.gamestreamHost;
    j["gamestreamHttpPort"] = f.gamestreamHttpPort;
    j["gamestreamAllowDoubleRefresh"] = f.gamestreamAllowDoubleRefresh;
    j["allowScreen"] = f.allowScreen;
    j["screenPort"] = f.screenPort;
    j["screenSupported"] = f.screenSupported;
    j["screenDisplayStrategy"] = f.screenDisplayStrategy;
    j["screenMatchClientMode"] = f.screenMatchClientMode;
    j["screenRefreshMultiplier"] = f.screenRefreshMultiplier;
    j["screenBlankPhysicalMonitors"] = f.screenBlankPhysicalMonitors;
    j["screenHdrMode"] = f.screenHdrMode;
    j["screenPhysicalDisplayId"] = f.screenPhysicalDisplayId;
    j["screenSoundStrategy"] = f.screenSoundStrategy;
    j["discoveryBroadcastEnabled"] = f.discoveryBroadcastEnabled;
    j["allowReversePairingWhenWindowClosed"] = f.allowReversePairingWhenWindowClosed;
    j["controllerAudio"] = f.controllerAudio;
    j["controllerAudioMic"] = f.controllerAudioMic;
    j["controllerAudioSpeaker"] = f.controllerAudioSpeaker;
    j["controllerAudioHaptics"] = f.controllerAudioHaptics;
    j["controllerAudioKeepDefaultDevice"] = f.controllerAudioKeepDefaultDevice;
    j["crashReporting"] = f.crashReporting;
    j["crashReportingActive"] = f.crashReportingActive;
    j["mdnsResponderActive"] = f.mdnsResponderActive;
    j["backendAvailable"] = f.backendAvailable;
    j["backend"] = f.backend;
    j["files"] = fileNoticesJson(f.files);
    return jsonDump(j);
}

inline JsonOut rxCountsJson(const RxCounts& rx) {
    JsonOut j;
    j["input"] = rx.input;
    j["heartbeat"] = rx.heartbeat;
    j["screenHeartbeat"] = rx.screenHeartbeat;
    j["motion"] = rx.motion;
    j["battery"] = rx.battery;
    j["pointer"] = rx.pointer;
    j["micAudio"] = rx.micAudio;
    j["malformed"] = rx.malformed;
    j["unknownType"] = rx.unknownType;
    j["runt"] = rx.runt;
    j["unknownToken"] = rx.unknownToken;
    return j;
}

inline JsonOut txCountsJson(const TxCounts& tx) {
    JsonOut j;
    j["packets"] = tx.packets;
    j["bytes"] = tx.bytes;
    j["heartbeatAck"] = tx.heartbeatAck;
    j["rumble"] = tx.rumble;
    j["lightbar"] = tx.lightbar;
    j["triggerEffects"] = tx.triggerEffects;
    j["playerLeds"] = tx.playerLeds;
    j["speakerAudio"] = tx.speakerAudio;
    j["hapticAudio"] = tx.hapticAudio;
    j["micLed"] = tx.micLed;
    j["pointerRefused"] = tx.pointerRefused;
    j["screenState"] = tx.screenState;
    j["sessionClose"] = tx.sessionClose;
    j["unroutable"] = tx.unroutable;
    j["encryptFailed"] = tx.encryptFailed;
    j["oversize"] = tx.oversize;
    j["sendFailed"] = tx.sendFailed;
    return j;
}

inline JsonOut audioCountsJson(const AudioStreamCounts& audio) {
    JsonOut j;
    j["micAccepted"] = audio.micAccepted;
    j["micDropped"] = audio.micDropped;
    j["micLate"] = audio.micLate;
    j["micDecoded"] = audio.micDecoded;
    j["micFecRecovered"] = audio.micFecRecovered;
    j["micConcealed"] = audio.micConcealed;
    j["speakerSent"] = audio.speakerSent;
    j["speakerSilenceSuppressed"] = audio.speakerSilenceSuppressed;
    j["speakerEncodeFailed"] = audio.speakerEncodeFailed;
    j["speakerLockContended"] = audio.speakerLockContended;
    j["hapticSent"] = audio.hapticSent;
    j["hapticSilenceSuppressed"] = audio.hapticSilenceSuppressed;
    j["hapticEncodeFailed"] = audio.hapticEncodeFailed;
    j["hapticLockContended"] = audio.hapticLockContended;
    j["hapticReducedToRumble"] = audio.hapticReducedToRumble;
    return j;
}

inline JsonOut buildDebugJsonObj(const StatusFields& f) {
    JsonOut j;
    j["listening"] = f.listening;
    j["packets"] = f.packets;
    j["submitOk"] = f.submitOk;
    j["submitFail"] = f.submitFail;
    j["lastLoopUs"] = f.lastLoopUs;
    j["maxLoopUs"] = f.maxLoopUs;
    j["peakLoopUs"] = f.peakLoopUs;
    j["senderIP"] = f.senderIP;
    j["udpPort"] = f.udpPort;
    j["webPort"] = f.webPort;
    j["decryptFail"] = f.decryptFail;
    j["replayDrop"] = f.replayDrop;
    j["backendAvailable"] = f.backendAvailable;
    j["backend"] = f.backend;
    j["mdnsResponderActive"] = f.mdnsResponderActive;
    j["clientApiListening"] = f.clientApiListening;
    j["uiAccess"] = f.uiAccess;
    j["connections"] = f.connections;
    j["controllers"] = f.controllers;
    j["maxControllers"] = f.maxControllers;

    j["rx"] = rxCountsJson(f.rx);
    j["tx"] = txCountsJson(f.tx);
    j["audio"] = audioCountsJson(f.audio);

    JsonOut pointer;
    pointer["injected"] = f.pointer.injected;
    pointer["refused"] = f.pointer.refused;
    j["pointer"] = std::move(pointer);

    JsonOut auth;
    auth["notPaired"] = f.authNotPaired;
    auth["badProof"] = f.authBadProof;
    j["auth"] = std::move(auth);

    j["sessionsReaped"] = f.sessionsReaped;
    j["screen"] = f.screen;
    return j;
}

inline std::string buildDebugJson(const StatusFields& f) { return jsonDump(buildDebugJsonObj(f)); }

// The dashboard's sender label: "none" until a packet has arrived, then the
// dotted quad of the last one.
inline std::string senderIpLabel(uint32_t nbo) { return nbo == 0 ? "none" : formatIPv4Nbo(nbo); }

// One server-sent event, framed as EventSource reads it.
inline std::string sseEvent(const std::string& event, const std::string& data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
}

inline JsonOut buildSseStatusObject(const StatusFields& f) {
    JsonOut j;
    j["listening"] = f.listening;
    j["packets"] = f.packets;
    j["senderIP"] = f.senderIP;
    j["udpPort"] = f.udpPort;
    j["autoStart"] = f.autoStart;
    j["backendAvailable"] = f.backendAvailable;
    j["backend"] = f.backend;
    j["submitOk"] = f.submitOk;
    j["submitFail"] = f.submitFail;
    j["lastLoopUs"] = f.lastLoopUs;
    j["decryptFail"] = f.decryptFail;
    j["replayDrop"] = f.replayDrop;
    j["logSeq"] = f.logSeq;
    j["files"] = fileNoticesJson(f.files);
    return j;
}

inline std::string buildUpdateJson(const UpdateStatusSnapshot& s) {
    JsonOut j;
    j["state"] = updateStateName(s.state);
    j["currentVersion"] = s.currentVersion;
    j["platformId"] = s.platformId;
    j["channel"] = s.channel;
    j["autoCheck"] = s.autoCheck;
    j["autoDownload"] = s.autoDownload;
    j["autoInstall"] = s.autoInstall;
    j["lastCheckEpoch"] = s.lastCheckEpoch;
    j["bytesDownloaded"] = s.bytesDownloaded;
    j["totalBytes"] = s.totalBytes;
    j["message"] = s.message;
    j["failedPhase"] = updateStateName(s.failedPhase);
    j["dismissed"] = s.dismissed;
    JsonOut info;
    info["available"] = s.info.available;
    info["version"] = s.info.version;
    info["channel"] = s.info.channel;
    info["assetName"] = s.info.assetName;
    info["assetSize"] = s.info.assetSize;
    info["assetSha256"] = s.info.assetSha256;
    info["htmlUrl"] = s.info.htmlUrl;
    info["publishedAtEpoch"] = s.info.publishedAtEpoch;
    info["installMethod"] = s.info.installMethod == InstallMethod::SelfInstall ? "self" : "manual";
    info["manualInstruction"] = s.info.manualInstruction;
    info["releaseNotes"] = s.info.releaseNotes;
    j["info"] = std::move(info);
    return jsonDump(j);
}

} // namespace satellite
