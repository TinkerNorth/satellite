// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin API pairing PIN/window, reverse-pairing, paired devices & GameStream PIN endpoints.
#include "net/routes_admin_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/gamestream_hook.h"
#include "core/json.h"
#include "core/session_service.h"
#include "net/admin_json.h"
#include "net/local_iface.h"
#include "net/machine_id.h"
#include "net/pairing.h"
#include "net/pairing_service.h"
#include "net/pin_rotation.h"
#include "net/routes_common.h"

#include <string>

using satellite::Json;
using satellite::JsonOut;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::admin_routes {

std::string buildPinJson(const RouteServices& services) {
    const PinSnapshot s = services.pins.snapshot();
    JsonOut j;
    j["state"] = pinStateName(s.state);
    j["windowOpen"] = s.windowOpen;
    j["currentPin"] = s.currentPin.view();
    j["previousPin"] = s.previousPin.view();
    j["pinDigits"] = s.pinDigits;
    j["secondsRemaining"] = s.secondsRemaining;
    j["retryAfterSec"] = s.retryAfterSec;
    if (s.windowOpen && !s.qrSecret.empty()) {
        j["qrSecret"] = s.qrSecret.view();
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        const auto ifaces = enumerateInterfaces(false);
        const int idx = chooseInterface(ifaces, cfg->networkInterface);
        const std::string hostIp =
            idx >= 0 ? ifaces[static_cast<size_t>(idx)].ipv4 : std::string("127.0.0.1");
        const std::string fp =
            services.certFingerprint != nullptr ? services.certFingerprint() : std::string();
        const std::string mac = primaryMacAddress(cfg->networkInterface);
        j["qrUri"] = buildQrPairingUri(hostIp, DEFAULT_CLIENT_PORT, fp, s.qrSecret.view(),
                                       ensureMachineId(), mac);
    } else {
        j["qrSecret"] = "";
        j["qrUri"] = "";
    }
    return jsonDump(j);
}

std::string buildPairRequestsJson() {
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

namespace {

void pinStatusRoute(const RouteServices& services, const Request&, Response& res) {
    replyJson(res, buildPinJson(services));
}

void pairWindowRoute(const RouteServices& services, const Request& req, Response& res) {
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

void gamestreamStatusRoute(const RouteServices& services, const Request&, Response& res) {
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

void gamestreamPinRoute(const RouteServices& services, const Request& req, Response& res) {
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

void pairRequestsRoute(const Request&, Response& res) { replyJson(res, buildPairRequestsJson()); }

void pairRespondRoute(const Request& req, Response& res) {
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
    if (!confirmPairing(deviceId)) {
        logMsg(LogLevel::WARN, "pairing",
               "Operator accept for " + deviceId + " rejected (no pending request)");
        replyJson(res, R"({"ok":false,"error":"no pending request"})");
        return;
    }
    logMsg(LogLevel::INFO, "pairing", "Operator accepted pairing for " + deviceId);
    replyJson(res, R"({"ok":true,"accepted":true})");
}

void devicesRoute(SessionService& svc, const Request&, Response& res) {
    replyJson(res, buildDevicesJson(svc));
}

void unpairDeviceRoute(const RouteServices& services, const Request& req, Response& res) {
    const std::string deviceId = req.matches[1].str();
    const UnpairDeviceOutcome outcome = unpairDeviceComplete(services.svc, services.pins, deviceId);
    if (!outcome.wasPaired) {
        replyError(res, 404, "device not paired");
        return;
    }
    logMsg(LogLevel::INFO, "pairing",
           "Unpaired device " + deviceId +
               (outcome.sessionsClosed > 0 ? " (live session closed)" : ""));
    JsonOut ok;
    ok["ok"] = true;
    ok["sessionsClosed"] = outcome.sessionsClosed;
    replyJson(res, jsonDump(ok));
}

void setPairedRoleAdminRoute(const Request& req, Response& res) {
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

} // namespace

void registerAdminPairingRoutes(httplib::Server& server, const RouteServices& services) {
    SessionService& svc = services.svc;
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
    server.Delete(R"(/api/devices/([^/]+))", [services](const Request& req, Response& res) {
        unpairDeviceRoute(services, req, res);
    });
    server.Post(R"(/api/paired/([^/]+)/role)", setPairedRoleAdminRoute);
}

} // namespace satellite::net::admin_routes
