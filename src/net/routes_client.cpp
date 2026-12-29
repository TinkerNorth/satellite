// SPDX-License-Identifier: LGPL-3.0-or-later

// Client API (sender-facing HTTPS) route table & shared auth/version guards.
#include "net/routes_client_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/hex.h"
#include "core/json.h"
#include "core/tracked_mutex.h"
#include "core/wire_stats.h"
#include "crypto.h"
#include "net/pairing.h"
#include "net/pairing_service.h"
#include "net/routes_common.h"
#include "net/session_crypto.h"

using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonStr;
using satellite::jsonTryInt;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::client_routes {

namespace {

std::string headerOrBody(const Request& req, const char* header, const char* bodyKey) {
    const auto hdr = req.headers.find(header);
    if (hdr != req.headers.end() && !hdr->second.empty()) return hdr->second;
    if (!req.body.empty()) return jsonStr(parseBody(req.body), bodyKey);
    return "";
}

void rejectUnauthorized(const Request& req, Response& res, const char* code,
                        const std::string& deviceId) {
    const bool badProof = std::string(code) == "BAD_PROOF";
    if (badProof) {
        satellite::g_wire.authBadProof.fetch_add(1, std::memory_order_relaxed);
    } else {
        satellite::g_wire.authNotPaired.fetch_add(1, std::memory_order_relaxed);
    }
    logMsg(LogLevel::WARN, "client",
           "401 unauthorized " + req.method + " " + req.path + " (" + code +
               (deviceId.empty() ? ", no deviceId supplied" : ", deviceId " + deviceId) + ")");
    res.status = 401;
    JsonOut err;
    err["error"] = "unauthorized";
    err["code"] = code;
    replyJson(res, jsonDump(err));
}

} // namespace

bool clientAuthed(const Request& req, Response& res, ClientAuth& out) {
    out.deviceId = headerOrBody(req, "X-Device-Id", "deviceId");
    const std::string proof = headerOrBody(req, "X-Hmac-Proof", "hmacProof");

    const char* code = "NOT_PAIRED";
    if (!out.deviceId.empty() && findPairedDevice(out.deviceId, out.device)) {
        const bool proven =
            hexDecode(out.device.sharedKeyHex, out.pairingKey.data(), out.pairingKey.size()) &&
            verifyHmacProof(out.pairingKey.data(), out.deviceId, proof);
        g_seenDevices.note(out.deviceId, out.device.name);
        if (proven) return true;
        code = "BAD_PROOF";
    }
    g_seenDevices.note(out.deviceId, "");
    rejectUnauthorized(req, res, code, out.deviceId);
    return false;
}

bool protocolVersionOk(const std::string& body, Response& res, long& pv) {
    pv = 1;
    jsonTryInt(parseBody(body), "protocolVersion", pv);
    if (pv >= PROTOCOL_VERSION_MIN && pv <= PROTOCOL_VERSION) return true;
    res.status = 409;
    JsonOut err;
    err["error"] = "protocol version unsupported";
    err["supported"] = PROTOCOL_VERSION;
    err["supportedMin"] = PROTOCOL_VERSION_MIN;
    replyJson(res, jsonDump(err));
    return false;
}

} // namespace satellite::net::client_routes

namespace {

httplib::Server::HandlerResponse nameClientThread(const Request&, Response&) {
    setThreadRole(ThreadRole::HttpClient);
    return httplib::Server::HandlerResponse::Unhandled;
}

} // namespace

void registerClientRoutes(httplib::Server& server, const RouteServices& services) {
    server.set_pre_routing_handler(nameClientThread);
    satellite::net::client_routes::registerClientPairRoutes(server, services);
    satellite::net::client_routes::registerClientSessionRoutes(server, services);
    satellite::net::client_routes::registerClientCatalogRoutes(server, services);
    satellite::net::client_routes::registerClientScreenRoutes(server, services);
}
