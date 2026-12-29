// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin (loopback web UI) route handlers. Each handler is a named function
// and registerAdminRoutes is the table that binds paths to them; the JSON
// builders used only by this surface stay file-static.
#include "routes_admin.h"
#include "admin_json.h"
#include "event_stream.h"
#include "net_compat.h"
#include "routes_common.h"
#include "screen_json.h"
#include "crypto.h"
#include "config.h"
#include "pairing.h"
#include "pairing_service.h"
#include "core/config_effects.h"
#include "core/config_json.h"
#include "core/config_patch.h"
#include "core/controller_db_service.h"
#include "core/diagnostics_bundle.h"
#include "core/feedback_test.h"
#include "core/event_broadcaster.h"
#include "core/json.h"
#include "core/platform_info.h"
#include "core/screen/screen_api.h"
#include "core/session_service.h"
#include "core/tracked_mutex.h"
#include "core/update_service.h"
#include "core/update_types.h"
#include "core/version.h"
#include "core/firewall_status.h"
#include "core/gamestream_hook.h"
#include "core/network_info.h"
#include "local_iface.h"
#include "machine_id.h"
#include "mdns_protocol.h"
#include "origin_guard.h"
#include "status_json.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

using satellite::applyConfigPatch;
using satellite::buildDebugJson;
using satellite::buildSseStatusObject;
using satellite::buildStatusJson;
using satellite::buildUpdateJson;
using satellite::ConfigEffects;
using satellite::ConfigEffectSinks;
using satellite::configPatchLogLine;
using satellite::ConfigPatchOutcome;
using satellite::EventBroadcaster;
using satellite::feedbackLaneName;
using satellite::Json;
using satellite::jsonBool;
using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonStr;
using satellite::PortRefusal;
using satellite::refusalName;
using satellite::senderIpLabel;
using satellite::serveEventStreams;
using satellite::sseEvent;
using satellite::StatusFields;

namespace crash = satellite::crash;

using Request = httplib::Request;
using Response = httplib::Response;

static constexpr const char* CACHE_CONTROL = "Cache-Control";
static constexpr const char* NO_CACHE = "no-cache";
static constexpr const char* ADMIN_CSP =
    "default-src 'self'; script-src 'self'; style-src 'self'; "
    "img-src 'self' data:; font-src 'self'; connect-src 'self'; "
    "object-src 'none'; base-uri 'self'; frame-ancestors 'none'";

static std::string buildPinJson(const RouteServices& services) {
    const PinSnapshot s = services.pins.snapshot();
    JsonOut j;
    j["state"] = pinStateName(s.state);
    j["windowOpen"] = s.windowOpen;
    j["currentPin"] = s.currentPin;
    j["previousPin"] = s.previousPin;
    j["pinDigits"] = s.pinDigits;
    j["secondsRemaining"] = s.secondsRemaining;
    j["retryAfterSec"] = s.retryAfterSec;
    if (s.windowOpen && !s.qrSecret.empty()) {
        j["qrSecret"] = s.qrSecret;
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        const auto ifaces = enumerateInterfaces(false);
        const int idx = chooseInterface(ifaces, cfg->networkInterface);
        const std::string hostIp =
            idx >= 0 ? ifaces[static_cast<size_t>(idx)].ipv4 : std::string("127.0.0.1");
        const std::string fp =
            services.certFingerprint != nullptr ? services.certFingerprint() : std::string();
        const std::string mac = primaryMacAddress(cfg->networkInterface);
        j["qrUri"] =
            buildQrPairingUri(hostIp, DEFAULT_CLIENT_PORT, fp, s.qrSecret, ensureMachineId(), mac);
    } else {
        j["qrSecret"] = "";
        j["qrUri"] = "";
    }
    return jsonDump(j);
}

static std::string buildPairRequestsJson() {
    const auto reqs = pendingPairRequests();
    JsonOut arr = JsonOut::array();
    for (const auto& r : reqs) {
        JsonOut o;
        o["deviceId"] = r.deviceId;
        o["deviceName"] = r.deviceName;
        o["clientIP"] = r.clientIP;
        o["pin"] = r.pin;
        o["secondsRemaining"] = r.secondsRemaining;
        arr.push_back(std::move(o));
    }
    return jsonDump(arr);
}

// The settings the status surfaces show, read from one config snapshot.
static void readConfigStatus(StatusFields& f) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    f.udpPort = cfg->udpPort;
    f.webPort = cfg->webPort;
    f.autoStart = cfg->autoStart;
    f.allowMouseControl = cfg->allowMouseControl;
    f.allowKeyboardControl = cfg->allowKeyboardControl;
    f.allowClipboardSync = cfg->allowClipboardSync;
    f.allowRemoteSleep = cfg->allowRemoteSleep;
    f.discoverLocalGames = cfg->discoverLocalGames;
    f.onGameExit = cfg->onGameExit;
    f.sessionMode = cfg->sessionMode;
    f.gamestreamHost = cfg->gamestreamHost;
    f.gamestreamHttpPort = cfg->gamestreamHttpPort;
    f.gamestreamAllowDoubleRefresh = cfg->gamestreamAllowDoubleRefresh;
    f.allowScreen = cfg->allowScreen;
    f.screenPort = cfg->screenPort;
    f.screenDisplayStrategy = cfg->screenDisplayStrategy;
    f.screenMatchClientMode = cfg->screenMatchClientMode;
    f.screenRefreshMultiplier = cfg->screenRefreshMultiplier;
    f.screenBlankPhysicalMonitors = cfg->screenBlankPhysicalMonitors;
    f.screenHdrMode = cfg->screenHdrMode;
    f.screenPhysicalDisplayId = cfg->screenPhysicalDisplayId;
    f.screenSoundStrategy = cfg->screenSoundStrategy;
    f.discoveryBroadcastEnabled = cfg->discoveryBroadcastEnabled;
    f.allowReversePairingWhenWindowClosed = cfg->allowReversePairingWhenWindowClosed;
    f.controllerAudio = cfg->controllerAudio;
    f.controllerAudioMic = cfg->controllerAudioMic;
    f.controllerAudioSpeaker = cfg->controllerAudioSpeaker;
    f.controllerAudioHaptics = cfg->controllerAudioHaptics;
    f.controllerAudioKeepDefaultDevice = cfg->controllerAudioKeepDefaultDevice;
    f.crashReporting = cfg->crashReporting;
}

// The receiver thread's counters, as the dashboard reads them.
static void readReceiverStatus(StatusFields& f) {
    f.listening = g_listening.load();
    f.packets = static_cast<uint64_t>(g_packetCount.load());
    f.submitOk = static_cast<uint64_t>(g_submitOk.load());
    f.submitFail = static_cast<uint64_t>(g_submitFail.load());
    f.lastLoopUs = static_cast<uint64_t>(g_lastLoopUs.load());
    f.decryptFail = static_cast<uint64_t>(g_decryptFail.load());
    f.replayDrop = static_cast<uint64_t>(g_replayDrop.load());
    f.senderIP = senderIpLabel(g_senderIP.load(std::memory_order_relaxed));
}

// The wire counters the debug page breaks down. `rx.input` is the receiver's
// own tally rather than the wire's, since every gamepad frame is counted where
// it is submitted.
static void readWireStatus(StatusFields& f) {
    const satellite::WireCounts w = satellite::g_wire.snapshot();
    f.rx = w.rx;
    f.rx.input = f.submitOk + f.submitFail;
    f.tx = w.tx;
    f.authNotPaired = w.authNotPaired;
    f.authBadProof = w.authBadProof;
    f.sessionsReaped = w.sessionsReaped;
}

static uint64_t currentLogSeq() { return logWriter().recent().published(); }

// The updater is wired per platform and null where it is not; a route that
// needs it says so with a 503.
static UpdateService* updaterOr503(UpdateService* updates, Response& res) {
    if (updates == nullptr) replyError(res, 503, "updater not initialized");
    return updates;
}

static void replyUpdateSnapshot(Response& res, const UpdateService& updater) {
    replyJson(res, buildUpdateJson(updater.snapshot()));
}

// Rejects cross-origin / rebound requests before any route runs.
static httplib::Server::HandlerResponse guardOrigin(const Request& req, Response& res) {
    setThreadRole(ThreadRole::HttpAdmin);
    const std::string host = req.get_header_value("Host");
    if (!host.empty() && !satellite::isLoopbackHost(host)) {
        replyError(res, 403, "forbidden host");
        return httplib::Server::HandlerResponse::Handled;
    }
    const bool mutating = req.method != "GET" && req.method != "HEAD" && req.method != "OPTIONS";
    if (mutating) {
        const std::string origin = req.get_header_value("Origin");
        if (!origin.empty() && !satellite::isLoopbackOrigin(origin)) {
            replyError(res, 403, "cross-site request blocked");
            return httplib::Server::HandlerResponse::Handled;
        }
    }
    return httplib::Server::HandlerResponse::Unhandled;
}

static void redirectToDashboard(const Request&, Response& res) { res.set_redirect("/dashboard"); }
static void redirectToSupport(const Request&, Response& res) { res.set_redirect("/support"); }

// SPA routes fall back to index.html. Cached in memory keyed by path, mtime
// and file size so SPA navigations avoid repeated disk reads while staying
// fresh when g_webDir changes in tests or during local development.
static void serveIndex(const Request&, Response& res) {
    struct IndexCache {
        std::mutex mtx;
        std::string path;
        std::filesystem::file_time_type mtime{};
        uintmax_t size = 0;
        std::string html;
    };
    static IndexCache cache;

    const std::string path = g_webDir + "/index.html";
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    const auto size = ec ? uintmax_t{0} : std::filesystem::file_size(path, ec);

    std::string html;
    if (!ec) {
        std::lock_guard<std::mutex> lk(cache.mtx);
        if (cache.path == path && cache.mtime == mtime && cache.size == size &&
            !cache.html.empty()) {
            html = cache.html;
        }
    }
    if (html.empty()) {
        html = readFile(path);
        if (html.empty()) {
            res.status = 404;
            return;
        }
        if (!ec) {
            std::lock_guard<std::mutex> lk(cache.mtx);
            cache.path = path;
            cache.mtime = mtime;
            cache.size = size;
            cache.html = html;
        }
    }
    res.set_header(CACHE_CONTROL, NO_CACHE);
    res.set_content(html, "text/html");
}

static void backendStatusRoute(const Request& req, Response& res) {
    if (req.has_param("refresh")) {
        const std::string v = req.get_param_value("refresh");
        if (v == "1" || v == "true") invalidateBackendStatusCache();
    }
    replyJson(res, buildBackendStatusJson());
}

static void installDriverRoute(const Request& req, Response& res) {
    const std::string id = jsonStr(parseBody(req.body), "id");
    if (id.empty()) {
        res.status = 400;
        JsonOut err;
        err["error"] = "missing id";
        err["code"] = "MISSING_ID";
        replyJson(res, jsonDump(err));
        return;
    }
    const satellite::DriverInstallResult result = installBundledDriverDetailed(id);
    invalidateBackendStatusCache();
    if (!result.ok) {
        res.status = (result.code == "ALREADY_RUNNING") ? 409 : 400;
        replyJson(res, satellite::buildDriverInstallResponseJson(result));
        return;
    }
    replyJson(res, satellite::buildDriverInstallResponseJson(result));
}

static void statusRoute(const RouteServices& services, const Request&, Response& res) {
    StatusFields f;
    f.backend = backendJsonObj(probeBackend());
    f.backendAvailable = services.svc.isBackendAvailable();
    readConfigStatus(f);
    f.screenSupported = services.svc.hostMediaSupport().screenSupported;
    f.crashReportingActive = services.crash.active != nullptr && services.crash.active();
    readReceiverStatus(f);
    f.mdnsResponderActive = g_mdnsResponderActive.load();
    replyJson(res, buildStatusJson(f));
}

static void netinfoRoute(const Request&, Response& res) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    NetworkInfo info;
    const std::string selected = cfg->networkInterface;
    info.udpPort = cfg->udpPort;
    info.screenPort = cfg->screenPort;
    info.webPort = cfg->webPort;
    info.discPort = cfg->discPort;
    info.allowPublic = cfg->allowPublicNetwork;
    info.clientPort = DEFAULT_CLIENT_PORT;
    info.mdnsPort = mdns::MULTICAST_PORT;
    info.selected = selected;
    info.interfaces = enumerateInterfaces(true);
    const int idx = chooseInterface(info.interfaces, selected);
    if (idx >= 0) {
        const LocalInterface& bound = info.interfaces[static_cast<size_t>(idx)];
        info.lanIp = bound.ipv4;
        info.device = bound.name;
        info.category = bound.category;
    }
    uint32_t ruleMask = 0;
    bool haveRule = false;
    if (selfInboundFirewallRules(ruleMask, haveRule)) {
        info.firewallSupported = true;
        info.firewallState = fw::firewallStateString(
            fw::evaluateFirewall(fw::profileBit(info.category), ruleMask, haveRule));
    }
    replyJson(res, buildNetworkInfoJson(info));
}

static void allowPublicRoute(const Request&, Response& res) {
    const bool ok = allowPublicFirewall();
    if (ok) {
        g_configStore->update([](Config& cfg) {
            cfg.allowPublicNetwork = true;
            return true;
        });
    }
    JsonOut resp;
    resp["ok"] = ok;
    replyJson(res, jsonDump(resp));
}

// The ports a patch asks for that another program holds. Found before the settings are
// locked, because it takes a socket; Satellite's own, which it may be about to leave, are
// none of these.
static std::set<long> portsOfOtherPrograms(const RouteServices& services, const Json& body) {
    const long screenPort = services.screen != nullptr ? services.screen->port() : 0;
    std::set<long> out;
    Config tried = *g_configStore->current();
    applyConfigPatch(body, tried, [&](long port) {
        if (port == g_listeningPort.load() || port == screenPort) return false;
        const bool held = netUdpPortIsHeld(static_cast<uint16_t>(port));
        if (held) out.insert(port);
        return held;
    });
    return out;
}

static void echoPort(JsonOut& reply, const std::string& key, int port,
                     const std::optional<PortRefusal>& refusal) {
    reply[key] = port;
    reply[key + "Rejected"] = refusal.has_value();
    if (refusal) reply[key + "Reason"] = refusalName(refusal);
}

// The form's patch, published in one update so a concurrent reader never sees
// half a POST. The response echoes the port in force, which after a rejection
// is the one that was already stored.
static void configRoute(const RouteServices& services, ConfigEffects& effects, const Request& req,
                        Response& res) {
    const Json body = parseBody(req.body);
    const std::set<long> held = portsOfOtherPrograms(services, body);
    const bool wasBlanking = g_configStore->screenBlankPhysicalMonitors();
    const std::shared_ptr<const Config> beforeCfg = g_configStore->current();
    const bool wasGamestream = beforeCfg->gamestreamHost;
    const int wasGamestreamPort = beforeCfg->gamestreamHttpPort;
    const bool wasGamestreamDoubleRefresh = beforeCfg->gamestreamAllowDoubleRefresh;
    ConfigPatchOutcome patch;
    const std::shared_ptr<const Config> cfg = g_configStore->update([&](Config& next) {
        patch = applyConfigPatch(body, next, [&](long port) { return held.contains(port); });
        return true;
    });
    services.svc.notifyAudioPolicyChanged();
    services.svc.notifyMousePolicyChanged();
    services.svc.setAllowKeyboardControl(cfg->allowKeyboardControl);
    services.svc.setAllowClipboardSync(cfg->allowClipboardSync);
    services.svc.notifyScreenPolicyChanged();
    if (services.gamestream != nullptr) {
        if (cfg->gamestreamHost &&
            (!wasGamestream || wasGamestreamPort != cfg->gamestreamHttpPort ||
             wasGamestreamDoubleRefresh != cfg->gamestreamAllowDoubleRefresh)) {
            services.gamestream->start(static_cast<uint16_t>(cfg->gamestreamHttpPort),
                                       cfg->gamestreamAllowDoubleRefresh);
        } else if (wasGamestream && !cfg->gamestreamHost) {
            services.gamestream->stop();
        }
    }
    if (services.screen != nullptr) {
        if (!wasBlanking && cfg->screenBlankPhysicalMonitors) {
            services.screen->beginBlankMonitorsConfirmation();
        } else if (wasBlanking && !cfg->screenBlankPhysicalMonitors) {
            services.screen->restorePhysicalDisplays();
        }
        services.screen->settingsChanged();
    }
    effects.apply(*g_configStore);
    logMsg(LogLevel::INFO, "web", configPatchLogLine(*cfg, patch));
    JsonOut resp;
    resp["ok"] = true;
    echoPort(resp, "udpPort", cfg->udpPort, patch.udpPort);
    echoPort(resp, "screenPort", cfg->screenPort, patch.screenPort);
    if (patch.screenDisplayStrategyRejected) resp["screenDisplayStrategyRejected"] = true;
    if (patch.screenRefreshMultiplierRejected) resp["screenRefreshMultiplierRejected"] = true;
    if (patch.screenHdrModeRejected) resp["screenHdrModeRejected"] = true;
    if (patch.screenSoundStrategyRejected) resp["screenSoundStrategyRejected"] = true;
    replyJson(res, jsonDump(resp));
}

static void versionRoute(const UpdateService* updates, const Request&, Response& res) {
    JsonOut j;
    j["version"] = SATELLITE_VERSION;
    j["platformId"] = (updates != nullptr) ? updates->snapshot().platformId : "unknown";
    replyJson(res, jsonDump(j));
}

static void updatesStatusRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) replyUpdateSnapshot(res, *updater);
}

static void updatesCheckRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestCheck(/*userInitiated=*/true);
        replyUpdateSnapshot(res, *updater);
    }
}

static void updatesDownloadRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestDownload();
        replyUpdateSnapshot(res, *updater);
    }
}

static void updatesRepairRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestRepair();
        replyUpdateSnapshot(res, *updater);
    }
}

static void updatesInstallRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestInstall();
        replyUpdateSnapshot(res, *updater);
    }
}

static void updatesRetryRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestRetry();
        replyUpdateSnapshot(res, *updater);
    }
}

// Cancel and dismiss are no-ops without an updater rather than errors: the
// dashboard sends them on a state it may only have inferred.
static void updatesCancelRoute(UpdateService* updates, const Request&, Response& res) {
    UpdateService* const updater = updates;
    if (updater == nullptr) {
        replyOk(res);
        return;
    }
    updater->cancelInFlight();
    replyUpdateSnapshot(res, *updater);
}

static void updatesDismissRoute(UpdateService* updates, const Request&, Response& res) {
    UpdateService* const updater = updates;
    if (updater == nullptr) {
        replyOk(res);
        return;
    }
    updater->dismiss();
    replyUpdateSnapshot(res, *updater);
}

static void updatesSkipRoute(UpdateService* updates, const Request& req, Response& res) {
    const std::string v = jsonStr(parseBody(req.body), "version");
    UpdateService* const updater = updates;
    if (v.empty() || updater == nullptr) {
        replyError(res, 400, "missing version");
        return;
    }
    updater->skipVersion(v);
    replyUpdateSnapshot(res, *updater);
}

static void updatesPreferencesRoute(UpdateService* updates, const Request& req, Response& res) {
    UpdateService* const updater = updaterOr503(updates, res);
    if (updater == nullptr) return;
    const Json body = parseBody(req.body);
    std::string channel = jsonStr(body, "channel");
    if (channel.empty()) channel = UPDATE_CHANNEL_STABLE;
    const bool autoCheck = jsonBool(body, "autoCheck");
    const bool autoDownload = jsonBool(body, "autoDownload");
    const bool autoInstall = jsonBool(body, "autoInstall");
    updater->updatePreferences(channel, autoCheck, autoDownload, autoInstall);
    logMsg(LogLevel::INFO, "web",
           "Update prefs: channel=" + channel + " autoCheck=" + (autoCheck ? "true" : "false") +
               " autoDownload=" + (autoDownload ? "true" : "false") +
               " autoInstall=" + (autoInstall ? "true" : "false"));
    replyUpdateSnapshot(res, *updater);
}

// PINs are echoed here for the dashboard; safe because this is the
// loopback-only admin surface.
static void pinStatusRoute(const RouteServices& services, const Request&, Response& res) {
    replyJson(res, buildPinJson(services));
}

// POST /api/pair/window: explicitly open a 120 s pairing window (4- or 6-digit PIN
// + single-use 128-bit QR secret) or close it early with {"close": true}.
static void pairWindowRoute(const RouteServices& services, const Request& req, Response& res) {
    const Json body = parseBody(req.body);
    if (jsonBool(body, "close", false)) {
        services.pins.closeWindow();
        logMsg(LogLevel::INFO, "pairing", "Operator closed pairing window");
        replyJson(res, buildPinJson(services));
        return;
    }
    long digits = 4;
    satellite::jsonTryInt(body, "digits", digits);
    const int d = (digits == 6) ? 6 : 4;
    services.pins.openWindow(d);
    logMsg(LogLevel::INFO, "pairing",
           "Operator opened 120 s pairing window (" + std::to_string(d) + "-digit PIN)");
    replyJson(res, buildPinJson(services));
}

static void gamestreamStatusRoute(const RouteServices& services, const Request&, Response& res) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    satellite::GameStreamStatus st;
    if (services.gamestream != nullptr) {
        st = services.gamestream->status();
    } else {
        st.compiled = false;
        st.enabled = cfg->gamestreamHost;
        st.running = false;
        st.httpPort = static_cast<uint16_t>(cfg->gamestreamHttpPort);
        st.httpsPort = static_cast<uint16_t>(
            cfg->gamestreamHttpPort > 5 ? cfg->gamestreamHttpPort - 5 : 47984);
    }
    JsonOut j;
    j["compiled"] = st.compiled;
    j["enabled"] = st.enabled;
    j["running"] = st.running;
    j["httpPort"] = st.httpPort;
    j["httpsPort"] = st.httpsPort;
    j["pairedClients"] = st.pairedClients;
    j["activeSessions"] = st.activeSessions;
    j["lastError"] = st.lastError;
    replyJson(res, jsonDump(j));
}

static void gamestreamPinRoute(const RouteServices& services, const Request& req, Response& res) {
    if (services.gamestream == nullptr) {
        replyError(res, 503, "gamestream host unavailable");
        return;
    }
    const std::string pin = jsonStr(parseBody(req.body), "pin");
    if (pin.empty()) {
        replyError(res, 400, "missing pin");
        return;
    }
    if (!services.gamestream->submitPin(pin)) {
        replyError(res, 400, "no pending gamestream pairing");
        return;
    }
    replyOk(res);
}

// Reverse-direction pairing (dish shows a PIN, operator accepts here).
// Localhost admin surface (operator is at the satellite), so no device auth.
static void pairRequestsRoute(const Request&, Response& res) {
    replyJson(res, buildPairRequestsJson());
}

static void pairRespondRoute(const Request& req, Response& res) {
    const Json body = parseBody(req.body);
    const std::string deviceId = jsonStr(body, "deviceId");
    const bool accept = jsonBool(body, "accept");
    if (deviceId.empty()) {
        res.status = 400;
        replyJson(res, R"({"ok":false,"error":"missing deviceId"})");
        return;
    }
    if (!accept) {
        declinePairing(deviceId);
        logMsg(LogLevel::INFO, "pairing", "Operator denied pairing request " + deviceId);
        replyJson(res, R"({"ok":true,"accepted":false})");
        return;
    }
    // Key minting + persistence live in pairing_service (shared with tray prompts).
    if (!confirmPairing(deviceId)) {
        logMsg(LogLevel::WARN, "pairing",
               "Operator accept for " + deviceId + " rejected (no pending request)");
        replyJson(res, R"({"ok":false,"error":"no pending request"})");
        return;
    }
    logMsg(LogLevel::INFO, "pairing", "Operator accepted pairing for " + deviceId);
    replyJson(res, R"({"ok":true,"accepted":true})");
}

static void devicesRoute(SessionService& svc, const Request&, Response& res) {
    replyJson(res, buildDevicesJson(svc));
}

// Admin unpair. Closes any live session first: an unpaired device must not
// keep streaming on a key the server no longer trusts.
static void unpairDeviceRoute(SessionService& svc, const Request& req, Response& res) {
    const std::string deviceId = req.matches[1].str();
    const int closed = svc.closeSessionsForDevice(deviceId, CLOSE_REASON_UNPAIRED);
    if (!forgetPairedDevice(deviceId)) {
        replyError(res, 404, "device not paired");
        return;
    }
    logMsg(LogLevel::INFO, "pairing",
           "Unpaired device " + deviceId + (closed > 0 ? " (live session closed)" : ""));
    JsonOut ok;
    ok["ok"] = true;
    ok["sessionsClosed"] = closed;
    replyJson(res, jsonDump(ok));
}

static void capabilitiesRoute(const RouteServices& services, const Request&, Response& res) {
    std::optional<satellite::HostMediaCapabilities> mediaCaps;
    if (services.screen != nullptr) mediaCaps = services.screen->hostCapabilities();
    replyJson(res, buildCapabilitiesJson(services.svc.hostMediaSupport(),
                                         mediaCaps ? &*mediaCaps : nullptr));
}

// The /api/debug fields. `maxUs` is the loop figure the caller read; the
// route reads and resets it, the diagnostics file only reads it.
static StatusFields readDebugFields(const RouteServices& services, const httplib::Server* clientApi,
                                    uint64_t maxUs) {
    SessionService& svc = services.svc;
    StatusFields f;
    f.backend = backendJsonObj(probeBackend());
    f.backendAvailable = svc.isBackendAvailable();
    readConfigStatus(f);
    readReceiverStatus(f);
    f.maxLoopUs = maxUs;
    f.peakLoopUs = satellite::g_wire.observePeakLoopUs(maxUs);
    f.mdnsResponderActive = g_mdnsResponderActive.load();
    f.clientApiListening = clientApi != nullptr && clientApi->is_running();
    f.uiAccess = g_uiAccess.load();
    f.connections = svc.activeSessionCount();
    f.controllers = svc.totalActiveControllers();
    f.maxControllers = MAX_BACKEND_CONTROLLERS;
    readWireStatus(f);
    f.audio = svc.audioCounts();
    f.pointer = svc.pointerCounts();
    if (services.screen != nullptr) f.screen = satellite::screen::screenDebugJson(*services.screen);
    return f;
}

static void debugRoute(const RouteServices& services, const httplib::Server* clientApi,
                       const Request&, Response& res) {
    // Read-and-reset: the figure is the worst loop since the last look.
    const uint64_t maxUs = g_maxLoopUs.exchange(0, std::memory_order_relaxed);
    replyJson(res, buildDebugJson(readDebugFields(services, clientApi, maxUs)));
}

static JsonOut planLanesJson(const std::vector<satellite::FeedbackLane>& lanes) {
    JsonOut out = JsonOut::array();
    for (const satellite::FeedbackLane lane : lanes) out.push_back(feedbackLaneName(lane));
    return out;
}

// POST /api/connections/:id/controllers/:idx/test: one burst of the existing
// feedback messages, each lane only when the descriptor claimed it.
static void testControllerRoute(SessionService& svc, const Request& req, Response& res) {
    Json body;
    std::vector<satellite::FeedbackLane> lanes;
    std::string bad;
    const bool parsed = satellite::jsonRequestBody(req.body, body) &&
                        satellite::parseFeedbackLanes(body, lanes, bad);
    if (!parsed) {
        replyError(res, 400, "lanes must be an array of known lanes (" + bad + ")");
        return;
    }
    const long idx = strtol(req.matches[2].str().c_str(), nullptr, 10);
    satellite::FeedbackTestPlan plan;
    const bool found =
        idx >= 0 && idx < MAX_CONTROLLERS_PER_CONN &&
        svc.testController(req.matches[1].str(), static_cast<uint8_t>(idx), lanes, plan);
    if (!found) {
        replyError(res, 404, "controller not found");
        return;
    }
    JsonOut j;
    j["sent"] = planLanesJson(plan.sent);
    j["skipped"] = planLanesJson(plan.skipped);
    replyJson(res, jsonDump(j));
}

static satellite::ControllerDbService* controllerDbOr503(satellite::ControllerDbService* db,
                                                         Response& res) {
    if (db == nullptr) replyError(res, 503, "controller database not loaded");
    return db;
}

static void controllerDbStatusRoute(satellite::ControllerDbService* controllerDb, const Request&,
                                    Response& res) {
    if (satellite::ControllerDbService* db = controllerDbOr503(controllerDb, res)) {
        replyJson(res, jsonDump(satellite::controllerDbStatusJson(db->status())));
    }
}

// Wakes the worker and answers at once; the dashboard reads the result from
// the status route.
static void controllerDbCheckRoute(satellite::ControllerDbService* controllerDb, const Request&,
                                   Response& res) {
    if (satellite::ControllerDbService* db = controllerDbOr503(controllerDb, res)) {
        db->requestCheck();
        replyJson(res, jsonDump(satellite::controllerDbStatusJson(db->status())));
    }
}

static const char* hostPlatformName() { return satellite::hostPlatformDisplayName(); }

static const char* hostArch() { return satellite::hostArchSlug(); }

// The connected clients as hosts and their pads, aliased in connection order;
// the paired devices that are not connected and the devices only met follow,
// for the log's sake, and every pairing key is "[redacted]" in log text.
static void readDiagnosticsSessions(SessionService& svc, const Config& cfg,
                                    satellite::DiagnosticsInput& in) {
    const auto snap = svc.getConnectionsSnapshot();
    std::vector<satellite::HostIdentity> connected;
    for (size_t i = 0; i < snap.connections.size(); i++) {
        const auto& cs = snap.connections[i];
        const std::string alias = satellite::hostAlias(i);
        connected.push_back({cs.deviceId, cs.deviceName, cs.clientIP});
        in.hosts.push_back({alias, cs.protocolVersion, deviceLinkStateName(cs.linkState)});
        for (const auto& c : cs.controllers) {
            satellite::DiagnosticsController d;
            d.host = alias;
            d.ctrlIdx = c.index;
            d.type = controllerTypeName(c.controllerType);
            d.backend = c.backendId;
            d.pluggedIn = c.pluggedIn;
            d.caps = c.caps;
            d.lastGameOutput = c.lastGameOutput;
            d.lastGameOutputAtMs = c.lastGameOutputAtMs;
            d.input = c.input;
            d.output = c.output;
            in.controllers.push_back(d);
        }
    }
    std::vector<satellite::HostIdentity> absent;
    for (const auto& d : cfg.pairedDevices) {
        const bool isConnected =
            std::any_of(connected.begin(), connected.end(),
                        [&d](const satellite::HostIdentity& h) { return h.deviceId == d.id; });
        if (!isConnected) absent.push_back({d.id, d.name, d.lastIP});
    }
    // Then every device the pairing and session routes met this run, paired
    // now or not: a rejected requester's name is in the log too.
    const std::vector<satellite::HostIdentity> seen = g_seenDevices.all();
    absent.insert(absent.end(), seen.begin(), seen.end());
    in.aliases = satellite::aliasHosts(connected, absent);
    satellite::aliasMachine(in.aliases, machineNames());
    for (const auto& d : cfg.pairedDevices) satellite::aliasSecret(in.aliases, d.sharedKeyHex);
    if (!cfg.screenRestoreToken.empty()) satellite::aliasSecret(in.aliases, cfg.screenRestoreToken);
}

// GET /api/diagnostics: the dish-diagnostics.v1 file, redacted in
// core/diagnostics_bundle before it leaves.
static void diagnosticsRoute(const RouteServices& services, const httplib::Server* clientApi,
                             const Request&, Response& res) {
    SessionService& svc = services.svc;
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    satellite::DiagnosticsInput in;
    in.nowEpoch = static_cast<int64_t>(std::time(nullptr));
    in.version = SATELLITE_VERSION;
    in.build = SATELLITE_VERSION_DOTTED;
    in.flavor = (services.updates != nullptr) ? services.updates->snapshot().platformId : "unknown";
    in.deviceModel = hostPlatformName();
    in.os = hostPlatformName();
    in.arch = hostArch();
    if (services.controllerDb != nullptr) in.controllerDb = services.controllerDb->status();
    readDiagnosticsSessions(svc, *cfg, in);
    const uint64_t maxUs = g_maxLoopUs.load(std::memory_order_relaxed);
    satellite::jsonParse(buildDebugJson(readDebugFields(services, clientApi, maxUs)), in.debug);
    satellite::jsonParse(buildBackendStatusJson(), in.backends);
    satellite::jsonParse(satellite::serializeConfig(*cfg), in.config);
    in.log = recentLogLines();
    replyJson(res, jsonDump(satellite::buildDiagnosticsBundle(in)));
}

static void replyNoScreen(Response& res) { replyError(res, 503, "screen unavailable"); }

static void replyScreenOverview(satellite::screen::IScreenServiceApi& screen, Response& res) {
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(screen.overview())));
}

static void screenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyScreenOverview(*screen, res);
}

static void stopScreenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    screen->stopShowing();
    logMsg(LogLevel::INFO, "screen", "The operator stopped the picture and the sound");
    replyScreenOverview(*screen, res);
}

static void restoreDisplaysRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    if (g_configStore) {
        g_configStore->update([](Config& cfg) {
            if (!cfg.screenBlankPhysicalMonitors) return false;
            cfg.screenBlankPhysicalMonitors = false;
            return true;
        });
    }
    const satellite::screen::ScreenOverview ov = screen->restorePhysicalDisplays();
    screen->settingsChanged();
    logMsg(LogLevel::INFO, "screen", "The operator restored physical displays");
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(ov)));
}

static void confirmBlankMonitorsRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(screen->confirmBlankMonitors())));
}

static void chooseScreenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(screen->chooseScreen())));
}

// A failed check is an answer, not an error: 200 with the step, why, and its number.
static void checkScreenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenCheckJson(screen->check())));
}

static void screenTargetsAdminRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::castTargetsJson(screen->castTargets(0U))));
}

static void screenCastAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                                 Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const Json body = parseBody(req.body);
    const std::string target = jsonStr(body, "target");
    if (target.empty()) {
        replyError(res, 400, "missing target");
        return;
    }
    const bool sound = jsonBool(body, "sound", true);
    // WEB-CAST-07: default Cast overlay is Off (D-96 / D-109).
    satellite::cast::StreamOverlayMode overlay = satellite::cast::StreamOverlayMode::Off;
    if (body.contains("overlay") && body["overlay"].is_string()) {
        if (const auto parsed = satellite::cast::parseStreamOverlayMode(jsonStr(body, "overlay"))) {
            overlay = *parsed;
        }
    }
    if (!screen->overview().allowed) {
        replyError(res, 403, "screen_disabled");
        return;
    }
    if (!screen->startCastAdmin(target, sound, overlay)) {
        replyError(res, 404, "unknown target");
        return;
    }
    replyScreenOverview(*screen, res);
}

static void screenOverlayAdminRoute(satellite::screen::IScreenServiceApi* screen,
                                    const Request& req, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    Json body;
    satellite::cast::StreamOverlayMode mode = satellite::cast::StreamOverlayMode::Off;
    if (!satellite::jsonRequestBody(req.body, body) ||
        !satellite::screen::parseOverlayRequest(body, mode)) {
        replyError(res, 400, "overlay must be off, intro or pinned");
        return;
    }
    const bool applied = screen->setCastOverlay(mode);
    JsonOut j;
    j["ok"] = true;
    j["overlay"] = satellite::cast::streamOverlayModeName(mode);
    j["appliedToCast"] = applied;
    replyJson(res, jsonDump(j));
}

static void unplugControllerAdminRoute(SessionService& svc, const Request& req, Response& res) {
    const std::string connId = req.matches[1].str();
    const unsigned long parsedIdx = std::strtoul(req.matches[2].str().c_str(), nullptr, 10);
    if (parsedIdx >= MAX_CONTROLLERS_PER_CONN) {
        replyError(res, 400, "invalid controller index");
        return;
    }
    uint16_t epoch = 0;
    if (!svc.removeController(connId, "", static_cast<uint8_t>(parsedIdx), epoch)) {
        replyError(res, 404, "controller not found");
        return;
    }
    logMsg(LogLevel::INFO, "web",
           "Admin unplugged controller #" + std::to_string(parsedIdx) + " on " + connId);
    JsonOut j;
    j["ok"] = true;
    j["connectionId"] = connId;
    j["controllerIndex"] = static_cast<uint32_t>(parsedIdx);
    j["epoch"] = epoch;
    replyJson(res, jsonDump(j));
}

static void deleteStreamAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                                   Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const uint32_t streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    const auto out = screen->deleteStreamV8({}, DeviceRole::Admin, streamId, false);
    if (out.error != satellite::screen::DomainError::None) {
        replyError(res, 404, "stream not found");
        return;
    }
    replyScreenOverview(*screen, res);
}

static void streamInputPolicyAdminRoute(satellite::screen::IScreenServiceApi* screen,
                                        const Request& req, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const auto streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    const Json body = parseBody(req.body);
    const auto parsed = satellite::screen::parseInputControlMode(jsonStr(body, "inputPolicy"));
    if (!parsed) {
        replyError(res, 400, "inputPolicy must be interactive, gamepad_only or view_only");
        return;
    }
    const auto err = screen->setStreamInputPolicy({}, DeviceRole::Admin, streamId, *parsed);
    if (err != satellite::screen::DomainError::None) {
        replyError(res, 404, "stream not found");
        return;
    }
    replyScreenOverview(*screen, res);
}

static void refreshAppsAdminRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    (void)screen->refreshAppsNow();
    replyScreenOverview(*screen, res);
}

static void panicMuteAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                                Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const Json body = parseBody(req.body);
    const bool muted = jsonBool(body, "muted", true);
    (void)screen->setPanicMuteGuests(DeviceRole::Admin, muted);
    replyScreenOverview(*screen, res);
}

static void setPairedRoleAdminRoute(const Request& req, Response& res) {
    const std::string deviceId = req.matches[1].str();
    const Json body = parseBody(req.body);
    const std::string roleStr = jsonStr(body, "role");
    if (roleStr != "admin" && roleStr != "guest") {
        replyError(res, 400, "role must be admin or guest");
        return;
    }
    const DeviceRole role = parseDeviceRole(roleStr, DeviceRole::Guest);
    if (!setPairedDeviceRole(deviceId, role)) {
        replyError(res, 404, "device not paired");
        return;
    }
    JsonOut j;
    j["ok"] = true;
    j["deviceId"] = deviceId;
    j["role"] = deviceRoleName(role);
    replyJson(res, jsonDump(j));
}

static void openScreenPermissionRoute(void (*open)(), Response& res) {
    if (open == nullptr) {
        replyError(res, 503, "system settings unavailable");
        return;
    }
    open();
    JsonOut ok;
    ok["ok"] = true;
    replyJson(res, jsonDump(ok));
}

static void connectionsRoute(SessionService& svc, const Request&, Response& res) {
    replyJson(res, buildConnectionsJson(svc));
}

// Admin kick is transient by design (a retrying client may re-PUT and
// reconnect; to keep a device out, unpair it). Close-notify rides first.
static void kickConnectionRoute(SessionService& svc, const Request& req, Response& res) {
    const std::string connId = req.matches[1].str();
    const int removed = svc.closeSessionById(connId, "", CLOSE_REASON_KICKED, /*notify=*/true);
    if (removed < 0) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut ok;
    ok["ok"] = true;
    ok["controllersRemoved"] = removed;
    replyJson(res, jsonDump(ok));
}

// `since` is the `seq` the viewer got last time, so the reply carries every
// entry written after that call and the `seq` to send next.
static void logsRoute(const Request& req, Response& res) {
    uint64_t since = 0;
    if (req.has_param("since")) {
        since = strtoull(req.get_param_value("since").c_str(), nullptr, 10);
    }
    replyJson(res, buildLogsJson(since));
}

// One SSE tick: every stream the dashboard multiplexes, in one write.
static std::string sseTick(const RouteServices& services) {
    SessionService& svc = services.svc;
    StatusFields f;
    f.backendAvailable = svc.isBackendAvailable();
    f.backend = backendJsonObj(probeBackend());
    readConfigStatus(f);
    readReceiverStatus(f);
    f.logSeq = currentLogSeq();

    std::string frame = sseEvent("status", jsonDump(buildSseStatusObject(f)));
    frame += sseEvent("connections", buildConnectionsJson(svc));
    // The dashboard renders one device-centric list, so it needs the paired
    // set on every tick, not just the live connections.
    frame += sseEvent("devices", buildDevicesJson(svc));
    if (services.updates != nullptr) {
        frame += sseEvent("update", buildUpdateJson(services.updates->snapshot()));
    }
    if (services.screen != nullptr) {
        frame += sseEvent(
            "screen", jsonDump(satellite::screen::screenOverviewJson(services.screen->overview())));
    }
    // Pushed each tick so the countdown ticks and a fresh tab sees current
    // state without a parallel /api/pin/status poll.
    frame += sseEvent("pin", buildPinJson(services));
    // Pushed each tick so the accept/deny panel appears the instant a dish asks.
    frame += sseEvent("pairRequests", buildPairRequestsJson());
    return frame;
}

// Admin server: web UI + admin API. Plain HTTP, 127.0.0.1, no auth.
void registerAdminRoutes(httplib::Server& server, const RouteServices& services,
                         const httplib::Server* clientApi) {
    SessionService& svc = services.svc;
    UpdateService* const updates = services.updates;
    satellite::ControllerDbService* const controllerDb = services.controllerDb;
    const auto effects =
        std::make_shared<ConfigEffects>(ConfigEffectSinks{[](bool on) { setAutoStart(on); },
                                                          [crash = services.crash](bool on) {
                                                              if (crash.setEnabled != nullptr) {
                                                                  crash.setEnabled(on);
                                                              }
                                                          }});
    const auto streams =
        std::make_shared<EventBroadcaster>([services] { return sseTick(services); });
    server.set_default_headers(httplib::Headers{
        {"X-Frame-Options", "DENY"},
        {"X-Content-Type-Options", "nosniff"},
        {"Referrer-Policy", "no-referrer"},
        {"Content-Security-Policy", ADMIN_CSP},
    });
    server.set_pre_routing_handler(guardOrigin);
    server.set_file_extension_and_mimetype_mapping("js", "application/javascript; charset=utf-8");
    server.set_mount_point("/", g_webDir, httplib::Headers{{CACHE_CONTROL, NO_CACHE}});
    server.Get("/", redirectToDashboard);
    server.Get("/dashboard", serveIndex);
    server.Get("/settings", serveIndex);
    server.Get("/debug", serveIndex);
    server.Get("/diagnostics", serveIndex);
    server.Get("/logs", serveIndex);
    server.Get("/support", serveIndex);
    server.Get("/donate", redirectToSupport);

    server.Get("/api/backend/status", backendStatusRoute);
    server.Post("/api/backend/install-driver", installDriverRoute);
    server.Get("/api/status",
               [services](const Request& req, Response& res) { statusRoute(services, req, res); });
    server.Get("/api/netinfo", netinfoRoute);
    server.Post("/api/network/allow-public", allowPublicRoute);
    server.Post("/api/config", [services, effects](const Request& req, Response& res) {
        configRoute(services, *effects, req, res);
    });
    server.Get("/api/version",
               [updates](const Request& req, Response& res) { versionRoute(updates, req, res); });

    server.Get("/api/updates/status", [updates](const Request& req, Response& res) {
        updatesStatusRoute(updates, req, res);
    });
    server.Post("/api/updates/check", [updates](const Request& req, Response& res) {
        updatesCheckRoute(updates, req, res);
    });
    server.Post("/api/updates/download", [updates](const Request& req, Response& res) {
        updatesDownloadRoute(updates, req, res);
    });
    server.Post("/api/updates/repair", [updates](const Request& req, Response& res) {
        updatesRepairRoute(updates, req, res);
    });
    server.Post("/api/updates/install", [updates](const Request& req, Response& res) {
        updatesInstallRoute(updates, req, res);
    });
    server.Post("/api/updates/retry", [updates](const Request& req, Response& res) {
        updatesRetryRoute(updates, req, res);
    });
    server.Post("/api/updates/cancel", [updates](const Request& req, Response& res) {
        updatesCancelRoute(updates, req, res);
    });
    server.Post("/api/updates/skip", [updates](const Request& req, Response& res) {
        updatesSkipRoute(updates, req, res);
    });
    server.Post("/api/updates/dismiss", [updates](const Request& req, Response& res) {
        updatesDismissRoute(updates, req, res);
    });
    server.Post("/api/updates/preferences", [updates](const Request& req, Response& res) {
        updatesPreferencesRoute(updates, req, res);
    });

    server.Get("/api/pin/status", [services](const Request& req, Response& res) {
        pinStatusRoute(services, req, res);
    });
    server.Post("/api/pair/window", [services](const Request& req, Response& res) {
        pairWindowRoute(services, req, res);
    });
    server.Get("/api/gamestream/status", [services](const Request& req, Response& res) {
        gamestreamStatusRoute(services, req, res);
    });
    server.Post("/api/gamestream/pin", [services](const Request& req, Response& res) {
        gamestreamPinRoute(services, req, res);
    });
    server.Get("/api/pair/requests", pairRequestsRoute);
    server.Post("/api/pair/respond", pairRespondRoute);

    server.Get("/api/devices",
               [&svc](const Request& req, Response& res) { devicesRoute(svc, req, res); });
    server.Delete(R"(/api/devices/([^/]+))",
                  [&svc](const Request& req, Response& res) { unpairDeviceRoute(svc, req, res); });
    server.Post(R"(/api/paired/([^/]+)/role)", setPairedRoleAdminRoute);
    server.Get("/api/server/capabilities", [services](const Request& req, Response& res) {
        capabilitiesRoute(services, req, res);
    });
    server.Get("/api/debug", [services, clientApi](const Request& req, Response& res) {
        debugRoute(services, clientApi, req, res);
    });
    server.Get("/api/connections",
               [&svc](const Request& req, Response& res) { connectionsRoute(svc, req, res); });
    server.Delete(R"(/api/connections/(\w+))", [&svc](const Request& req, Response& res) {
        kickConnectionRoute(svc, req, res);
    });
    server.Post(R"(/api/connections/(\w+)/controllers/(\d+)/test)",
                [&svc](const Request& req, Response& res) { testControllerRoute(svc, req, res); });
    server.Delete(
        R"(/api/connections/(\w+)/controllers/(\d+))",
        [&svc](const Request& req, Response& res) { unplugControllerAdminRoute(svc, req, res); });
    server.Get("/api/diagnostics", [services, clientApi](const Request& req, Response& res) {
        diagnosticsRoute(services, clientApi, req, res);
    });
    server.Get("/api/controller-db/status", [controllerDb](const Request& req, Response& res) {
        controllerDbStatusRoute(controllerDb, req, res);
    });
    server.Post("/api/controller-db/check", [controllerDb](const Request& req, Response& res) {
        controllerDbCheckRoute(controllerDb, req, res);
    });
    satellite::screen::IScreenServiceApi* const screen = services.screen;
    server.Get("/api/screen",
               [screen](const Request&, Response& res) { screenRoute(screen, res); });
    server.Get("/api/screen/targets",
               [screen](const Request&, Response& res) { screenTargetsAdminRoute(screen, res); });
    server.Post("/api/screen/cast", [screen](const Request& req, Response& res) {
        screenCastAdminRoute(screen, req, res);
    });
    server.Post("/api/screen/overlay", [screen](const Request& req, Response& res) {
        screenOverlayAdminRoute(screen, req, res);
    });
    server.Delete(R"(/api/screen/streams/(\d+))", [screen](const Request& req, Response& res) {
        deleteStreamAdminRoute(screen, req, res);
    });
    server.Post(R"(/api/screen/streams/(\d+)/input-policy)",
                [screen](const Request& req, Response& res) {
                    streamInputPolicyAdminRoute(screen, req, res);
                });
    server.Post("/api/screen/roster/panic-mute", [screen](const Request& req, Response& res) {
        panicMuteAdminRoute(screen, req, res);
    });
    server.Post("/api/screen/stop",
                [screen](const Request&, Response& res) { stopScreenRoute(screen, res); });
    server.Post("/api/screen/apps/refresh",
                [screen](const Request&, Response& res) { refreshAppsAdminRoute(screen, res); });
    server.Post("/api/screen/restore-displays",
                [screen](const Request&, Response& res) { restoreDisplaysRoute(screen, res); });
    server.Post("/api/screen/confirm-blank-monitors", [screen](const Request&, Response& res) {
        confirmBlankMonitorsRoute(screen, res);
    });
    server.Post("/api/screen/confirm-blanking", [screen](const Request&, Response& res) {
        confirmBlankMonitorsRoute(screen, res);
    });
    server.Post("/api/screen/choose-screen",
                [screen](const Request&, Response& res) { chooseScreenRoute(screen, res); });
    server.Post("/api/screen/selftest",
                [screen](const Request&, Response& res) { checkScreenRoute(screen, res); });
    server.Post("/api/screen/open-system-settings",
                [open = services.openScreenPermission](const Request&, Response& res) {
                    openScreenPermissionRoute(open, res);
                });
    server.Get("/api/logs", logsRoute);
    serveEventStreams(server, "/api/events", streams);
}
