// SPDX-License-Identifier: LGPL-3.0-or-later

// Client API host-probe, capabilities, sleep, catalog & controller-DB mirror endpoints.
#include "net/routes_client_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/catalog.h"
#include "core/controller_db.h"
#include "core/controller_db_service.h"
#include "core/json.h"
#include "core/screen/screen_api.h"
#include "core/session_service.h"
#include "core/version.h"
#include "net/local_iface.h"
#include "net/machine_id.h"
#include "net/net_compat.h"
#include "net/routes_common.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

using satellite::jsonDump;
using satellite::JsonOut;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::client_routes {

namespace {

void capabilitiesRoute(const RouteServices& services, const Request&, Response& res) {
    std::optional<satellite::HostMediaCapabilities> mediaCaps;
    if (services.screen != nullptr) mediaCaps = services.screen->hostCapabilities();
    replyJson(res, buildCapabilitiesJson(services.svc.hostMediaSupport(),
                                         mediaCaps ? &*mediaCaps : nullptr));
}

void hostProbeRoute(const Request&, Response& res) {
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    std::vector<std::string> allMacs;
    const std::string primaryMac = primaryMacAddress(cfg->networkInterface, &allMacs);
    char hostname[256] = {};
    const std::string hostName =
        (netGetHostname(hostname, sizeof(hostname) - 1) && hostname[0] != '\0')
            ? std::string(hostname)
            : std::string("Satellite");
    const int gsHttp = cfg->gamestreamHttpPort > 0 ? cfg->gamestreamHttpPort : 47989;
    JsonOut j;
    j["software"] = "satellite";
    j["machineId"] = ensureMachineId();
    j["hostName"] = hostName;
    j["serverVersion"] = SATELLITE_VERSION;
    j["protocolVersion"] = PROTOCOL_VERSION;
    if (!primaryMac.empty()) j["macAddress"] = primaryMac;
    j["macAddresses"] = allMacs;
    j["gamestreamHost"]["enabled"] = cfg->gamestreamHost;
    j["gamestreamHost"]["httpPort"] = gsHttp;
    j["gamestreamHost"]["httpsPort"] = gsHttp > 5 ? (gsHttp - 5) : 47984;
    j["multiStream"]["supported"] = true;
    j["multiStream"]["maxStreams"] = satellite::screen::MAX_ACTIVE_STREAMS;
    j["multiStream"]["maxCastLanes"] = satellite::screen::MAX_CAST_LANES_V8;
    j["inputModel"]["maxGamepads"] = MAX_BACKEND_CONTROLLERS;
    j["inputModel"]["multiCursorDesktop"] = false;
    j["inputModel"]["perDisplayAbsolutePointer"] = true;
    replyJson(res, jsonDump(j));
}

void hostSleepRoute(const RouteServices& services, const Request& req, Response& res) {
    ClientAuth auth;
    if (!clientAuthed(req, res, auth)) return;
    if (!g_configStore->allowRemoteSleep()) {
        res.status = 403;
        JsonOut err;
        err["error"] = "forbidden";
        err["code"] = "REMOTE_SLEEP_DISABLED";
        replyJson(res, jsonDump(err));
        return;
    }
    if (services.screen != nullptr) services.screen->stopShowing();
    logMsg(LogLevel::INFO, "client",
           "Remote sleep requested by paired device " + auth.deviceId + " (" + req.remote_addr +
               ")");
#ifdef SATELLITE_BUILD_TESTS
    replyOk(res);
#else
    if (!triggerSystemSleep()) {
        replyError(res, 500, "sleep command failed");
        return;
    }
    replyOk(res);
#endif
}

void catalogRoute(const SessionService& svc, const satellite::ControllerDbService* controllerDb,
                  const Request& req, Response& res) {
    const std::string locale =
        satellite::resolveCatalogLocale(req.get_header_value("Accept-Language"));
    const auto controllers = activeControllerDb(controllerDb);
    const std::string etag =
        satellite::catalogETag(SATELLITE_VERSION, locale, controllers->db.dbVersion);
    res.set_header("ETag", etag);
    res.set_header("Vary", "Accept-Language");
    if (req.get_header_value("If-None-Match") == etag) {
        res.status = 304;
        return;
    }
    const std::string langJson = readFile(g_webDir + "/lang/" + locale + ".json");
    const std::string enJson = (locale == "en") ? langJson : readFile(g_webDir + "/lang/en.json");
    replyJson(res, satellite::buildCatalogJson(locale, langJson, enJson, SATELLITE_VERSION,
                                               catalogBackendTraits(), controllers->db,
                                               svc.hostMediaSupport()));
}

void replyMirrorFile(const satellite::ControllerDbService* controllerDb, const Request& req,
                     Response& res, const std::string& path) {
    const auto snap = activeControllerDb(controllerDb);
    satellite::MirrorFile file;
    if (!satellite::controllerDbMirrorFile(*snap, path, file)) {
        replyError(res, 404, "not in the active controller database");
        return;
    }
    res.set_header("ETag", file.etag);
    if (satellite::ifNoneMatchHits(req.get_header_value("If-None-Match"), file.etag)) {
        res.status = 304;
        return;
    }
    res.set_content(*file.bytes, JSON_MIME);
}

void catalogImageRoute(const Request& req, Response& res) {
    const std::string slug = req.matches[1].str();
    const auto& slugs = satellite::catalogImageSlugs();
    const bool known = std::find(slugs.begin(), slugs.end(), slug) != slugs.end();
    const std::string svg = known ? readFile(g_webDir + "/img/catalog/" + slug + ".svg") : "";
    if (svg.empty()) {
        replyError(res, 404, "unknown catalog image");
        return;
    }
    const std::string etag = std::string("\"") + SATELLITE_VERSION + "\"";
    res.set_header("ETag", etag);
    if (req.get_header_value("If-None-Match") == etag) {
        res.status = 304;
        return;
    }
    res.set_content(svg, "image/svg+xml");
}

} // namespace

void registerClientCatalogRoutes(httplib::Server& server, const RouteServices& services) {
    SessionService& svc = services.svc;
    const satellite::ControllerDbService* const controllerDb = services.controllerDb;
    server.Get("/api/host", hostProbeRoute);
    server.Post("/api/host/sleep", [services](const Request& req, Response& res) {
        hostSleepRoute(services, req, res);
    });
    server.Get("/api/server/capabilities", [services](const Request& req, Response& res) {
        capabilitiesRoute(services, req, res);
    });
    server.Get("/api/catalog", [&svc, controllerDb](const Request& req, Response& res) {
        catalogRoute(svc, controllerDb, req, res);
    });
    server.Get(R"(/api/catalog/images/([\w-]+))", catalogImageRoute);
    server.Get("/api/controllers/v1/manifest.json",
               [controllerDb](const Request& req, Response& res) {
                   replyMirrorFile(controllerDb, req, res, satellite::CONTROLLER_DB_MANIFEST);
               });
    server.Get("/api/controllers/v1/controllers.json",
               [controllerDb](const Request& req, Response& res) {
                   replyMirrorFile(controllerDb, req, res, satellite::CONTROLLER_DB_RECORDS);
               });
    server.Get(R"(/api/controllers/v1/strings/([A-Za-z-]+)\.json)",
               [controllerDb](const Request& req, Response& res) {
                   replyMirrorFile(controllerDb, req, res,
                                   "strings/" + req.matches[1].str() + ".json");
               });
}

} // namespace satellite::net::client_routes
