// SPDX-License-Identifier: LGPL-3.0-or-later

// Client API connection, controller slot & per-connection diagnostics endpoints.
#include "net/routes_client_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/connection_diagnostics.h"
#include "core/controller_db_service.h"
#include "core/descriptor_json.h"
#include "core/hex.h"
#include "core/json.h"
#include "core/platform_info.h"
#include "core/session_service.h"
#include "core/version.h"
#include "core/wire_stats.h"
#include "net/pairing.h"
#include "net/pairing_service.h"
#include "net/routes_common.h"
#include "net/status_json.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

using satellite::capsJsonObj;
using satellite::Json;
using satellite::jsonBool;
using satellite::jsonDump;
using satellite::jsonObject;
using satellite::JsonOut;
using satellite::jsonRequestBody;
using satellite::jsonStr;
using satellite::parseControllerDescriptors;
using satellite::parseDescriptorObject;
using satellite::saturateToByte;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::client_routes {

namespace {

JsonOut controllerApplyObj(const ControllerApplyResult& r) {
    JsonOut j;
    j["ctrlIdx"] = r.ctrlIdx;
    j["result"] = applyResultName(r.result);
    j["appliedType"] = r.appliedType;
    if (r.backendId.empty()) {
        j["backend"] = nullptr;
    } else {
        j["backend"] = r.backendId;
    }
    JsonOut motion;
    motion["sinkSupportedForType"] = r.motionSinkSupportedForType;
    motion["backendOk"] = r.motionBackendOk;
    j["motion"] = std::move(motion);
    return j;
}

JsonOut grantObj(bool granted, const std::string& denyReason) {
    JsonOut j;
    j["granted"] = granted;
    if (!granted && !denyReason.empty()) j["reason"] = denyReason;
    return j;
}

std::string buildUpsertResponseJson(const SessionUpsertResult& r) {
    JsonOut j;
    j["connectionId"] = r.connectionId;
    j["token"] = hexEncodeBE32(r.token);
    j["sessionSalt"] = hexEncode(r.sessionSalt, r.sessionSaltLen);
    j["epoch"] = r.epoch;
    j["maxControllers"] = r.maxControllers;
    j["protocolVersion"] = r.protocolVersion;
    JsonOut controllers = JsonOut::array();
    for (const auto& c : r.controllers) controllers.push_back(controllerApplyObj(c));
    j["controllers"] = std::move(controllers);
    JsonOut hostFeatures;
    hostFeatures["mouseControl"] = grantObj(r.mouseControlGranted, r.mouseControlDenyReason);
    if (r.keyboardControlRequested) {
        hostFeatures["keyboardControl"] =
            grantObj(r.keyboardControlGranted, r.keyboardControlDenyReason);
    }
    if (r.clipboardRequested) {
        hostFeatures["clipboard"] = grantObj(r.clipboardGranted, r.clipboardDenyReason);
    }
    if (r.screenRequested) {
        hostFeatures["screen"] = grantObj(r.screen.granted, r.screen.denyReason);
    }
    j["hostFeatures"] = std::move(hostFeatures);
    return jsonDump(j);
}

JsonOut sessionViewControllerObj(const SessionService::SessionView::CtrlView& c) {
    JsonOut o;
    o["ctrlIdx"] = c.ctrlIdx;
    o["active"] = true;
    o["appliedType"] = c.appliedType;
    o["caps"] = capsJsonObj(c.caps);
    o["touchpadMode"] = touchpadModeName(c.touchpadMode);
    if (c.backendId.empty()) {
        o["backend"] = nullptr;
    } else {
        o["backend"] = c.backendId;
    }
    if (c.preferredBackend.empty()) {
        o["preferredBackend"] = nullptr;
    } else {
        o["preferredBackend"] = c.preferredBackend;
    }
    JsonOut motion;
    motion["sinkSupportedForType"] = c.motionSinkSupportedForType;
    motion["backendOk"] = c.motionBackendOk;
    o["motion"] = std::move(motion);
    return o;
}

std::string buildSessionViewJson(const SessionService::SessionView& v) {
    JsonOut j;
    j["connectionId"] = v.connectionId;
    j["deviceId"] = v.deviceId;
    j["epoch"] = v.epoch;
    j["protocolVersion"] = v.protocolVersion;
    j["maxControllers"] = MAX_BACKEND_CONTROLLERS;
    JsonOut controllers = JsonOut::array();
    for (const auto& c : v.controllers) controllers.push_back(sessionViewControllerObj(c));
    j["controllers"] = std::move(controllers);
    JsonOut hostFeatures;
    hostFeatures["mouseControl"] = grantObj(v.mouseControlGranted, v.mouseControlDenyReason);
    if (v.keyboardControlRequested) {
        hostFeatures["keyboardControl"] =
            grantObj(v.keyboardControlGranted, v.keyboardControlDenyReason);
    }
    if (v.clipboardRequested) {
        hostFeatures["clipboard"] = grantObj(v.clipboardGranted, v.clipboardDenyReason);
    }
    if (v.screenRequested) {
        hostFeatures["screen"] = grantObj(v.screen.granted, v.screen.denyReason);
    }
    j["hostFeatures"] = std::move(hostFeatures);
    return jsonDump(j);
}

void upsertConnectionRoute(SessionService& svc, const Request& req, Response& res) {
    if (!g_appRunning) {
        replyError(res, 503, "shutting down");
        return;
    }
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    Json body;
    if (!jsonRequestBody(req.body, body)) {
        replyError(res, 400, "body must be a JSON object");
        return;
    }
    long pv = PROTOCOL_VERSION;
    if (!protocolVersionOk(req.body, res, pv)) return;
    if (pv < PROTOCOL_VERSION) {
        logMsg(LogLevel::WARN, "client",
               "device " + auth.deviceId + " speaks protocol v" + std::to_string(pv) +
                   " (current v" + std::to_string(PROTOCOL_VERSION) +
                   "): update the Dish app for the full feature set");
    }

    std::string deviceName = jsonStr(body, "deviceName");
    if (deviceName.empty()) deviceName = auth.device.name;
    g_seenDevices.note(auth.deviceId, deviceName);

    std::vector<ControllerDescriptor> descriptors;
    if (!parseControllerDescriptors(body, descriptors)) {
        logMsg(LogLevel::WARN, "client",
               "PUT /api/connections: malformed controllers array (ctrlIdx and type are "
               "required) from " +
                   auth.deviceId);
        replyError(res, 400, "controllers entries require ctrlIdx and type");
        return;
    }

    const Json wantedFeatures = jsonObject(body, "hostFeatures");
    const bool mouseRequested = jsonBool(wantedFeatures, "mouseControl");
    const bool screenRequested = jsonBool(wantedFeatures, "screen");
    const bool keyboardRequested = jsonBool(wantedFeatures, "keyboardControl");
    const bool clipboardRequested = jsonBool(wantedFeatures, "clipboard");

    const auto result = svc.upsertSession(
        auth.deviceId, deviceName, req.remote_addr, auth.pairingKey, descriptors, mouseRequested,
        static_cast<int>(pv), screenRequested, keyboardRequested, clipboardRequested);
    if (!result.ok) {
        const bool full = result.error == UPSERT_ERROR_TOO_MANY_SESSIONS;
        replyError(res, full ? 503 : 500, result.error);
        return;
    }
    refreshPairedDeviceIdentity(auth.deviceId, req.remote_addr, deviceName,
                                jsonStr(body, "clientFormFactor"), jsonStr(body, "clientPlatform"));
    replyJson(res, buildUpsertResponseJson(result));
}

void sessionViewRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    const auto view = svc.getSessionView(req.matches[1].str(), auth.deviceId);
    if (!view.found) {
        replyError(res, 404, "connection not found");
        return;
    }
    replyJson(res, buildSessionViewJson(view));
}

void closeSessionRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    const int removed = svc.closeSessionById(req.matches[1].str(), auth.deviceId,
                                             CLOSE_REASON_REPLACED, /*notify=*/false);
    if (removed < 0) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut ok;
    ok["ok"] = true;
    ok["controllersRemoved"] = removed;
    replyJson(res, jsonDump(ok));
}

uint8_t ctrlIdxFromPath(const Request& req) {
    return saturateToByte(strtol(req.matches[2].str().c_str(), nullptr, 10));
}

void putControllerRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    ControllerDescriptor d;
    if (!parseDescriptorObject(parseBody(req.body), /*requireIdx=*/false, d)) {
        replyError(res, 400, "descriptor requires type");
        return;
    }
    d.ctrlIdx = ctrlIdxFromPath(req);
    ControllerApplyResult ar;
    uint16_t epoch = 0;
    if (!svc.applyController(req.matches[1].str(), auth.deviceId, d, ar, epoch)) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut j;
    j["epoch"] = epoch;
    j["controller"] = controllerApplyObj(ar);
    replyJson(res, jsonDump(j));
}

void deleteControllerRoute(SessionService& svc, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    uint16_t epoch = 0;
    if (!svc.removeController(req.matches[1].str(), auth.deviceId, ctrlIdxFromPath(req), epoch)) {
        replyError(res, 404, "connection not found");
        return;
    }
    JsonOut ok;
    ok["ok"] = true;
    ok["epoch"] = epoch;
    replyJson(res, jsonDump(ok));
}

satellite::ConnectionController
connectionController(const SessionService::ConnectionSnapshot::CtrlInfo& c) {
    satellite::ConnectionController out;
    out.ctrlIdx = c.index;
    out.requestedType = c.requestedType;
    out.appliedType = c.controllerType;
    out.backend = c.backendId;
    out.composite = c.composite;
    out.pluggedIn = c.pluggedIn;
    out.caps = c.caps;
    out.touchpadMode = c.touchpadMode;
    out.motionSinkSupportedForType = c.motionSinkSupportedForType;
    out.motionBackendOk = c.motionBackendOk;
    out.serial = c.serial;
    out.pluggedAtMs = c.pluggedAtMs;
    out.input = c.input;
    out.output = c.output;
    out.lastGameOutput = c.lastGameOutput;
    out.lastGameOutputAtMs = c.lastGameOutputAtMs;
    return out;
}

std::vector<satellite::ConnectionBackend> connectionBackends() {
    const std::string preferred = probeBackend().id;
    std::vector<satellite::ConnectionBackend> out;
    for (const satellite::BackendRuntimeStatus& st : enumerateBackends()) {
        satellite::ConnectionBackend b;
        b.id = st.id;
        b.available = st.available;
        b.driver = st.driverVersion;
        b.bundled = st.bundledVersion;
        b.preferred = st.id == preferred;
        const satellite::BackendDescriptor* d = satellite::backendDescriptorById(st.id);
        if (d != nullptr) b.lifecycle = d->lifecycle;
        out.push_back(std::move(b));
    }
    return out;
}

Json connectionCounters(SessionService& svc) {
    const satellite::WireCounts w = satellite::g_wire.snapshot();
    satellite::RxCounts rx = w.rx;
    rx.input = g_submitOk.load() + g_submitFail.load();
    JsonOut rejected;
    rejected["decryptFail"] = g_decryptFail.load();
    rejected["replayDrop"] = g_replayDrop.load();
    rejected["malformed"] = w.rx.malformed;
    rejected["unknownType"] = w.rx.unknownType;
    rejected["runt"] = w.rx.runt;
    rejected["unknownToken"] = w.rx.unknownToken;
    rejected["authNotPaired"] = w.authNotPaired;
    rejected["authBadProof"] = w.authBadProof;
    JsonOut j;
    j["rx"] = satellite::rxCountsJson(rx);
    j["tx"] = satellite::txCountsJson(w.tx);
    j["audio"] = satellite::audioCountsJson(svc.audioCounts());
    j["rejected"] = std::move(rejected);
    Json out;
    satellite::jsonParse(jsonDump(j), out);
    return out;
}

Json controllerAudioGrants(const SessionService& svc) {
    Json caps;
    satellite::jsonParse(buildCapabilitiesJson(svc.hostMediaSupport()), caps);
    return jsonObject(caps, "controllerAudio");
}

void readOtherClients(const SessionService::ConnectionsSnapshot& snap,
                      const std::string& connectionId,
                      satellite::ConnectionDiagnosticsInput& in) {
    for (const auto& cs : snap.connections) {
        if (cs.connectionId != connectionId) {
            in.others.push_back({cs.deviceId, cs.deviceName, cs.clientIP});
        }
    }
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    for (const PairedDevice& d : cfg->pairedDevices) {
        in.secrets.push_back(d.sharedKeyHex);
        if (d.id != in.self.deviceId) in.others.push_back({d.id, d.name, d.lastIP});
    }
    if (!cfg->screenRestoreToken.empty()) in.secrets.push_back(cfg->screenRestoreToken);
    for (const PairRequestView& pending : pendingPairRequests()) {
        if (pending.deviceId != in.self.deviceId) {
            in.others.push_back({pending.deviceId, pending.deviceName, pending.clientIP});
        }
    }
    for (const satellite::HostIdentity& seen : g_seenDevices.all()) {
        const bool isSelf =
            seen.deviceId == in.self.deviceId && seen.deviceName == in.self.deviceName;
        if (!isSelf) in.others.push_back(seen);
    }
}

bool readConnectionDiagnostics(SessionService& svc,
                               const satellite::ControllerDbService* controllerDb,
                               const std::string& connectionId, const std::string& deviceId,
                               satellite::ConnectionDiagnosticsInput& in) {
    const SessionService::ConnectionsSnapshot snap = svc.getConnectionsSnapshot();
    const auto own =
        std::find_if(snap.connections.begin(), snap.connections.end(),
                     [&](const SessionService::ConnectionSnapshot& cs) {
                         return cs.connectionId == connectionId && cs.deviceId == deviceId;
                     });
    if (own == snap.connections.end()) return false;
    in.connectionId = own->connectionId;
    in.self = {own->deviceId, own->deviceName, own->clientIP};
    for (const auto& c : own->controllers) in.controllers.push_back(connectionController(c));
    readOtherClients(snap, connectionId, in);
    in.version = SATELLITE_VERSION;
    in.platform = satellite::hostPlatformSlug();
    in.protocolMin = PROTOCOL_VERSION_MIN;
    in.protocolMax = PROTOCOL_VERSION;
    in.uptimeS = svc.uptimeSeconds();
    in.backends = connectionBackends();
    in.grants = controllerAudioGrants(svc);
    in.counters = connectionCounters(svc);
    if (controllerDb != nullptr) in.controllerDb = controllerDb->status();
    in.machineNames = machineNames();
    in.log = recentLogLines();
    return true;
}

void connectionDiagnosticsRoute(SessionService& svc,
                                const satellite::ControllerDbService* controllerDb,
                                const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    satellite::ConnectionDiagnosticsInput in;
    if (!readConnectionDiagnostics(svc, controllerDb, req.matches[1].str(), auth.deviceId, in)) {
        replyError(res, 404, "connection not found");
        return;
    }
    replyJson(res, jsonDump(satellite::buildConnectionDiagnostics(in)));
}

} // namespace

void registerClientSessionRoutes(httplib::Server& server, const RouteServices& services) {
    SessionService& svc = services.svc;
    const satellite::ControllerDbService* const controllerDb = services.controllerDb;
    server.Put("/api/connections",
               [&svc](const Request& req, Response& res) { upsertConnectionRoute(svc, req, res); });
    server.Get(R"(/api/connections/(\w+))",
               [&svc](const Request& req, Response& res) { sessionViewRoute(svc, req, res); });
    server.Delete(R"(/api/connections/(\w+))",
                  [&svc](const Request& req, Response& res) { closeSessionRoute(svc, req, res); });
    server.Get(R"(/api/connections/(\w+)/diagnostics)",
               [&svc, controllerDb](const Request& req, Response& res) {
                   connectionDiagnosticsRoute(svc, controllerDb, req, res);
               });
    server.Put(R"(/api/connections/(\w+)/controllers/(\d+))",
               [&svc](const Request& req, Response& res) { putControllerRoute(svc, req, res); });
    server.Delete(
        R"(/api/connections/(\w+)/controllers/(\d+))",
        [&svc](const Request& req, Response& res) { deleteControllerRoute(svc, req, res); });
}

} // namespace satellite::net::client_routes
