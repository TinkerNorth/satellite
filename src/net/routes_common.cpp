// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared route helpers, moved verbatim from webserver.cpp (D10). The moved
// functions lost their `static` (they are now shared across the two route
// TUs); their bodies are unchanged.
#include "routes_common.h"
#include "local_iface.h"
#include "net_compat.h"
#include "pairing.h"
#include "pairing_service.h"
#include "pin_rotation.h"

#include "app/app_state.h"
#include "core/controller_db_service.h"
#include "core/file_util.h"
#include "core/log_ring.h"
#include "core/log_writer.h"
#include "core/screen/stream_params.h"
#include "core/session_service.h"
#include "core/types.h"

#include <fstream>

using satellite::Json;
using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonRequestBody;

void replyJson(httplib::Response& res, const std::string& body) {
    res.set_content(body, JSON_MIME);
}

void replyOk(httplib::Response& res) { replyJson(res, R"({"ok":true})"); }

void replyError(httplib::Response& res, int status, const std::string& message) {
    res.status = status;
    JsonOut err;
    err["error"] = message;
    replyJson(res, jsonDump(err));
}

Json parseBody(const std::string& body) {
    Json j;
    if (!jsonRequestBody(body, j)) return Json::object();
    return j;
}

// Web UI keys all backend-status copy off (id, errorCode).
JsonOut backendJsonObj(const BackendStatus& s) {
    JsonOut j;
    j["id"] = s.id;
    j["supported"] = s.supported;
    j["available"] = s.available;
    if (s.errorCode == nullptr) {
        j["errorCode"] = nullptr;
    } else {
        j["errorCode"] = std::string(s.errorCode);
    }
    return j;
}

std::string buildBackendJson(const BackendStatus& s) { return jsonDump(backendJsonObj(s)); }

std::string buildBackendJson() { return buildBackendJson(probeBackend()); }

// GET /api/backend/status: the legacy singular object plus the per-host
// `backends` array, so the dashboard can render remediation for every
// unavailable backend rather than only the preferred one.
static bool controllerAudioEnabled() { return g_configStore->current()->controllerAudio; }

// The per-direction wire gates, for the capabilities block below. Separate from
// the master switch on purpose: the client learns what will actually flow, and
// the catalog stays static identity (its ETag is version, locale and the
// active controller database's dbVersion, so a runtime setting must never
// reach it).
static ControllerAudioPolicy controllerAudioPolicy() { return g_configStore->audioPolicy(); }

JsonOut buildBackendStatusJsonObj() {
    JsonOut j = backendJsonObj(probeBackend());
    j["backends"] = satellite::buildBackendsJsonObj(enumerateBackends(), controllerAudioEnabled());
    j["driverInstallInFlight"] = isDriverInstallInFlight();
    return j;
}

std::string buildBackendStatusJson() { return jsonDump(buildBackendStatusJsonObj()); }

// Static facts that shape the catalog, folded over the host's enumerated
// backends (registry identity, not live health — the catalog only changes on
// server upgrade; live health is /api/server/capabilities).
satellite::CatalogBackendTraits catalogBackendTraits() {
    // keyboardControlSupported stays false on every backend: the host has no
    // keystroke injection path yet. The field is published so the client gates
    // on it instead of hardwiring the assumption; flip it when injection lands.
    return satellite::deriveCatalogTraits(enumerateBackends());
}

// GET /api/server/capabilities: CURRENT dynamic state (the static
// what-exists layer is /api/catalog).
JsonOut buildCapabilitiesJsonObj(const HostMediaSupport& media,
                                 const satellite::HostMediaCapabilities* mediaCaps) {
    // Enumerate ONCE and thread it: backend/backends/motion/host must agree
    // within one response, so they can't each re-probe and race a driver
    // unplug mid-build. The singular `backend` object keeps the legacy shape.
    BackendStatus s = probeBackend();
    std::vector<satellite::BackendRuntimeStatus> all = enumerateBackends();
    satellite::CatalogBackendTraits traits = satellite::deriveCatalogTraits(all);
    const bool audio = controllerAudioEnabled();
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    std::vector<std::string> allMacs;
    const std::string primaryMac = primaryMacAddress(cfg->networkInterface, &allMacs);

    JsonOut j;
    j["protocolVersion"] = PROTOCOL_VERSION;
    j["serverVersion"] = SATELLITE_VERSION;
    j["maxControllers"] = MAX_BACKEND_CONTROLLERS;
    if (!primaryMac.empty()) j["macAddress"] = primaryMac;
    j["macAddresses"] = allMacs;
    j["backend"] = backendJsonObj(s);
    j["backends"] = satellite::buildBackendsJsonObj(all, audio);
    JsonOut motion;
    motion["available"] = (s.available && traits.ds4MotionSupported);
    j["motion"] = std::move(motion);

    JsonOut host =
        satellite::buildHostBlockJsonObj(traits, s.available, g_configStore->allowMouseControl(),
                                         media, g_configStore->allowScreen(), mediaCaps);
    // Protocol 7 additive host capabilities.
    const bool inputPlatformSupported = true;
    const bool pointerLive =
        host["mouseControl"].contains("available") && host["mouseControl"]["available"].get<bool>();
    host["mouseControl"]["absolute"] = pointerLive;
    host["keyboardControl"]["supported"] = inputPlatformSupported;
    host["keyboardControl"]["available"] = g_configStore->allowKeyboardControl();
    host["clipboard"]["supported"] = true;
    host["clipboard"]["available"] = g_configStore->allowClipboardSync();
    host["touchPen"]["supported"] = inputPlatformSupported;
    host["touchPen"]["available"] = pointerLive;
    host["power"]["sleepSupported"] = true;
    host["power"]["sleepAllowed"] = g_configStore->allowRemoteSleep();
    if (!host["screen"].contains("codecs")) { host["screen"]["codecs"] = JsonOut::array(); }
    if (!host["screen"].contains("encoders")) { host["screen"]["encoders"] = JsonOut::array(); }
    if (!host["screen"].contains("chroma444")) { host["screen"]["chroma444"] = false; }
    if (!host["screen"].contains("pyrowave")) { host["screen"]["pyrowave"] = false; }
    if (!host["screen"].contains("virtualDisplayMaxWidth")) {
        host["screen"]["virtualDisplayMaxWidth"] = 0;
    }
    if (!host["screen"].contains("virtualDisplayMaxHeight")) {
        host["screen"]["virtualDisplayMaxHeight"] = 0;
    }
    if (!host["screen"].contains("virtualDisplayMaxRefreshHz")) {
        host["screen"]["virtualDisplayMaxRefreshHz"] = 0;
    }
    if (!host["screen"].contains("physicalMaxRefreshHz")) {
        host["screen"]["physicalMaxRefreshHz"] = 0;
    }
    if (!host["screen"].contains("liveReconfigureSupported")) {
        host["screen"]["liveReconfigureSupported"] = true;
    }
    if (!host["screen"].contains("pacingModes")) {
        host["screen"]["pacingModes"] = JsonOut::array({"lowest_latency", "balanced", "smooth"});
    }
    host["screen"]["maxAudioChannels"] = satellite::screen::AUDIO_MAX_CHANNELS;
    host["screen"]["librarySupported"] = true;
    host["screen"]["forceCloseSupported"] = true;
    host["sound"]["maxChannels"] = satellite::screen::AUDIO_MAX_CHANNELS;
    const int gsHttp = cfg->gamestreamHttpPort > 0 ? cfg->gamestreamHttpPort : 47989;
    host["gamestreamHost"]["enabled"] = cfg->gamestreamHost;
    host["gamestreamHost"]["httpPort"] = gsHttp;
    host["gamestreamHost"]["httpsPort"] = gsHttp > 5 ? (gsHttp - 5) : 47984;
    host["multiStream"]["supported"] = true;
    host["multiStream"]["maxStreams"] = 16;
    host["multiStream"]["maxCastLanes"] = 4;
    host["inputModel"]["maxGamepads"] = MAX_BACKEND_CONTROLLERS;
    host["inputModel"]["multiCursorDesktop"] = false;
    host["inputModel"]["perDisplayAbsolutePointer"] = true;
    j["host"] = std::move(host);
    // What will ACTUALLY flow, which is why this ANDs in backend capability
    // that the raw setting does not: a host whose only backend cannot carry
    // audio streams nothing however the switches are set. The per-backend
    // `audio` field stays the place to learn WHICH backend can.
    const bool anyBackendCarriesAudio = traits.ds4MicSupported || traits.ds4SpeakerSupported ||
                                        traits.dualsenseMicSupported ||
                                        traits.dualsenseSpeakerSupported;
    const bool audioLive = audio && anyBackendCarriesAudio;
    const ControllerAudioPolicy policy = controllerAudioPolicy();
    JsonOut audioBlock;
    audioBlock["enabled"] = audioLive;
    audioBlock["mic"] = audioLive && policy.mic;
    audioBlock["speaker"] = audioLive && policy.speaker;
    // Narrower than the others: the lanes exist on one pad's endpoint, so a
    // host whose backends carry audio but no DualSense composite streams no
    // haptics whatever the switch says. Covers both renderings of the lane,
    // the waveform and its rumble reduction.
    audioBlock["hapticAudio"] = audioLive && policy.haptics && traits.dualsenseHapticAudioSupported;
    j["controllerAudio"] = std::move(audioBlock);
    return j;
}

std::string buildCapabilitiesJson(const HostMediaSupport& media,
                                  const satellite::HostMediaCapabilities* mediaCaps) {
    return jsonDump(buildCapabilitiesJsonObj(media, mediaCaps));
}

std::string readFile(const std::string& path) {
    return satellite::readFileString(satellite::pathFromUtf8(path));
}

std::shared_ptr<const satellite::ControllerDbSnapshot>
activeControllerDb(const satellite::ControllerDbService* controllerDb) {
    if (controllerDb != nullptr) return controllerDb->active();
    return std::make_shared<const satellite::ControllerDbSnapshot>();
}

std::vector<std::string> machineNames() {
    char hostname[256] = {};
    const bool named = netGetHostname(hostname, sizeof(hostname) - 1) && hostname[0] != '\0';
    if (!named) return {};
    const std::string full(hostname);
    const std::string label = full.substr(0, full.find('.'));
    if (label == full) return {full};
    return {full, label};
}

std::vector<satellite::DiagnosticsLogLine> recentLogLines() {
    std::vector<satellite::LogRingEntry> entries;
    logWriter().recent().copySince(0, entries);
    std::vector<satellite::DiagnosticsLogLine> out;
    out.reserve(entries.size());
    for (const auto& e : entries) {
        out.push_back({e.record.timestampNs / 1'000'000, satellite::logLevelLabel(e.record.level),
                       std::string(e.record.sourceText()), std::string(e.record.messageText())});
    }
    return out;
}

UnpairDeviceOutcome unpairDeviceComplete(SessionService& svc, PinRotation& pins,
                                         const std::string& deviceId) {
    UnpairDeviceOutcome out;
    out.wasPaired = forgetPairedDevice(deviceId);
    denyPairRequest(deviceId);
    pins.forgetDevice(deviceId);
    out.sessionsClosed = svc.closeSessionsForDevice(deviceId, CLOSE_REASON_UNPAIRED);
    return out;
}
