// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin API system, config, backend, connections, diagnostics, debug & logs endpoints.
#include "net/routes_admin_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/config_effects.h"
#include "core/config_json.h"
#include "core/config_patch.h"
#include "core/controller_db_service.h"
#include "core/diagnostics_bundle.h"
#include "core/feedback_test.h"
#include "core/firewall_status.h"
#include "core/gamestream_hook.h"
#include "core/json.h"
#include "core/network_info.h"
#include "core/platform_info.h"
#include "core/screen/screen_api.h"
#include "core/session_service.h"
#include "core/update_service.h"
#include "core/version.h"
#include "core/wire_stats.h"
#include "net/admin_json.h"
#include "net/local_iface.h"
#include "net/mdns_protocol.h"
#include "net/net_compat.h"
#include "net/routes_common.h"
#include "net/screen_json.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <optional>
#include <set>
#include <string>

using satellite::applyConfigPatch;
using satellite::buildDebugJson;
using satellite::buildStatusJson;
using satellite::ConfigEffects;
using satellite::ConfigEffectSinks;
using satellite::configPatchLogLine;
using satellite::ConfigPatchOutcome;
using satellite::feedbackLaneName;
using satellite::Json;
using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonStr;
using satellite::PortRefusal;
using satellite::refusalName;
using satellite::StatusFields;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::admin_routes {

namespace {

void backendStatusRoute(const Request& req, Response& res) {
    if (req.has_param("refresh")) {
        const std::string v = req.get_param_value("refresh");
        if (v == "1" || v == "true") invalidateBackendStatusCache();
    }
    replyJson(res, buildBackendStatusJson());
}

void installDriverRoute(const Request& req, Response& res) {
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

void statusRoute(const RouteServices& services, const Request&, Response& res) {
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

void netinfoRoute(const Request&, Response& res) {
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

void allowPublicRoute(const Request&, Response& res) {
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

std::set<long> portsOfOtherPrograms(const RouteServices& services, const Json& body) {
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

void echoPort(JsonOut& reply, const std::string& key, int port,
              const std::optional<PortRefusal>& refusal) {
    reply[key] = port;
    reply[key + "Rejected"] = refusal.has_value();
    if (refusal) reply[key + "Reason"] = refusalName(refusal);
}

void configRoute(const RouteServices& services, ConfigEffects& effects, const Request& req,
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

void capabilitiesRoute(const RouteServices& services, const Request&, Response& res) {
    std::optional<satellite::HostMediaCapabilities> mediaCaps;
    if (services.screen != nullptr) mediaCaps = services.screen->hostCapabilities();
    replyJson(res, buildCapabilitiesJson(services.svc.hostMediaSupport(),
                                         mediaCaps ? &*mediaCaps : nullptr));
}

StatusFields readDebugFields(const RouteServices& services, const httplib::Server* clientApi,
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

void debugRoute(const RouteServices& services, const httplib::Server* clientApi, const Request&,
                Response& res) {
    const uint64_t maxUs = g_maxLoopUs.exchange(0, std::memory_order_relaxed);
    replyJson(res, buildDebugJson(readDebugFields(services, clientApi, maxUs)));
}

JsonOut planLanesJson(const std::vector<satellite::FeedbackLane>& lanes) {
    JsonOut out = JsonOut::array();
    for (const satellite::FeedbackLane lane : lanes) out.push_back(feedbackLaneName(lane));
    return out;
}

void testControllerRoute(SessionService& svc, const Request& req, Response& res) {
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

void unplugControllerAdminRoute(SessionService& svc, const Request& req, Response& res) {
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

satellite::ControllerDbService* controllerDbOr503(satellite::ControllerDbService* db,
                                                   Response& res) {
    if (db == nullptr) replyError(res, 503, "controller database not loaded");
    return db;
}

void controllerDbStatusRoute(satellite::ControllerDbService* controllerDb, const Request&,
                             Response& res) {
    if (satellite::ControllerDbService* db = controllerDbOr503(controllerDb, res)) {
        replyJson(res, jsonDump(satellite::controllerDbStatusJson(db->status())));
    }
}

void controllerDbCheckRoute(satellite::ControllerDbService* controllerDb, const Request&,
                            Response& res) {
    if (satellite::ControllerDbService* db = controllerDbOr503(controllerDb, res)) {
        db->requestCheck();
        replyJson(res, jsonDump(satellite::controllerDbStatusJson(db->status())));
    }
}

void readDiagnosticsSessions(SessionService& svc, const Config& cfg,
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
    const std::vector<satellite::HostIdentity> seen = g_seenDevices.all();
    absent.insert(absent.end(), seen.begin(), seen.end());
    in.aliases = satellite::aliasHosts(connected, absent);
    satellite::aliasMachine(in.aliases, machineNames());
    for (const auto& d : cfg.pairedDevices) satellite::aliasSecret(in.aliases, d.sharedKeyHex);
    if (!cfg.screenRestoreToken.empty()) satellite::aliasSecret(in.aliases, cfg.screenRestoreToken);
}

void diagnosticsRoute(const RouteServices& services, const httplib::Server* clientApi,
                      const Request&, Response& res) {
    SessionService& svc = services.svc;
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    satellite::DiagnosticsInput in;
    in.nowEpoch = static_cast<int64_t>(std::time(nullptr));
    in.version = SATELLITE_VERSION;
    in.build = SATELLITE_VERSION_DOTTED;
    in.flavor = (services.updates != nullptr) ? services.updates->snapshot().platformId : "unknown";
    in.deviceModel = satellite::hostPlatformDisplayName();
    in.os = satellite::hostPlatformDisplayName();
    in.arch = satellite::hostArchSlug();
    if (services.controllerDb != nullptr) in.controllerDb = services.controllerDb->status();
    readDiagnosticsSessions(svc, *cfg, in);
    const uint64_t maxUs = g_maxLoopUs.load(std::memory_order_relaxed);
    satellite::jsonParse(buildDebugJson(readDebugFields(services, clientApi, maxUs)), in.debug);
    satellite::jsonParse(buildBackendStatusJson(), in.backends);
    satellite::jsonParse(satellite::serializeConfig(*cfg), in.config);
    in.log = recentLogLines();
    replyJson(res, jsonDump(satellite::buildDiagnosticsBundle(in)));
}

void connectionsRoute(SessionService& svc, const Request&, Response& res) {
    replyJson(res, buildConnectionsJson(svc));
}

void kickConnectionRoute(SessionService& svc, const Request& req, Response& res) {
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

void logsRoute(const Request& req, Response& res) {
    uint64_t since = 0;
    if (req.has_param("since")) {
        since = strtoull(req.get_param_value("since").c_str(), nullptr, 10);
    }
    replyJson(res, buildLogsJson(since));
}

} // namespace

void registerAdminSystemRoutes(httplib::Server& server, const RouteServices& services,
                               const httplib::Server* clientApi) {
    SessionService& svc = services.svc;
    satellite::ControllerDbService* const controllerDb = services.controllerDb;
    const auto effects =
        std::make_shared<ConfigEffects>(ConfigEffectSinks{[](bool on) { setAutoStart(on); },
                                                          [crash = services.crash](bool on) {
                                                              if (crash.setEnabled != nullptr) {
                                                                  crash.setEnabled(on);
                                                              }
                                                          }});

    server.Get("/api/backend/status", backendStatusRoute);
    server.Post("/api/backend/install-driver", installDriverRoute);
    server.Get("/api/status",
               [services](const Request& req, Response& res) { statusRoute(services, req, res); });
    server.Get("/api/netinfo", netinfoRoute);
    server.Post("/api/network/allow-public", allowPublicRoute);
    server.Post("/api/config", [services, effects](const Request& req, Response& res) {
        configRoute(services, *effects, req, res);
    });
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
    server.Get("/api/logs", logsRoute);
}

} // namespace satellite::net::admin_routes
