// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin (loopback web UI) server setup, CSP/origin guards, SPA fallback, and
// top-level route table registrar.
#include "net/routes_admin_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/tracked_mutex.h"
#include "core/wire_stats.h"
#include "net/origin_guard.h"
#include "net/routes_common.h"

#include <filesystem>
#include <mutex>
#include <string>

using Request = httplib::Request;
using Response = httplib::Response;

namespace {

constexpr const char* CACHE_CONTROL = "Cache-Control";
constexpr const char* NO_CACHE = "no-cache";
constexpr const char* ADMIN_CSP = "default-src 'self'; script-src 'self'; style-src 'self'; "
                                  "img-src 'self' data:; font-src 'self'; connect-src 'self'; "
                                  "object-src 'none'; base-uri 'self'; frame-ancestors 'none'";

httplib::Server::HandlerResponse guardOrigin(const Request& req, Response& res) {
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

void redirectToDashboard(const Request&, Response& res) { res.set_redirect("/dashboard"); }
void redirectToSupport(const Request&, Response& res) { res.set_redirect("/support"); }

void serveIndex(const Request&, Response& res) {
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

} // namespace

namespace satellite::net::admin_routes {

void readConfigStatus(satellite::StatusFields& f) {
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

void readReceiverStatus(satellite::StatusFields& f) {
    f.listening = g_listening.load();
    f.packets = static_cast<uint64_t>(g_packetCount.load());
    f.submitOk = static_cast<uint64_t>(g_submitOk.load());
    f.submitFail = static_cast<uint64_t>(g_submitFail.load());
    f.lastLoopUs = static_cast<uint64_t>(g_lastLoopUs.load());
    f.decryptFail = static_cast<uint64_t>(g_decryptFail.load());
    f.replayDrop = static_cast<uint64_t>(g_replayDrop.load());
    f.senderIP = satellite::senderIpLabel(g_senderIP.load(std::memory_order_relaxed));
}

void readWireStatus(satellite::StatusFields& f) {
    const satellite::WireCounts w = satellite::g_wire.snapshot();
    f.rx = w.rx;
    f.rx.input = f.submitOk + f.submitFail;
    f.tx = w.tx;
    f.authNotPaired = w.authNotPaired;
    f.authBadProof = w.authBadProof;
    f.sessionsReaped = w.sessionsReaped;
}

} // namespace satellite::net::admin_routes

void registerAdminRoutes(httplib::Server& server, const RouteServices& services,
                         const httplib::Server* clientApi) {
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

    satellite::net::admin_routes::registerAdminSystemRoutes(server, services, clientApi);
    satellite::net::admin_routes::registerAdminUpdateRoutes(server, services);
    satellite::net::admin_routes::registerAdminPairingRoutes(server, services);
    satellite::net::admin_routes::registerAdminScreenRoutes(server, services);
    satellite::net::admin_routes::registerAdminEventRoutes(server, services);
}
