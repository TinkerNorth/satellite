// SPDX-License-Identifier: LGPL-3.0-or-later

// Server lifecycle + wiring ONLY. Route handlers live in routes_admin.cpp
// (loopback web UI + admin API) and routes_client.cpp (sender-facing HTTPS
// API), with the helpers both share in routes_common.cpp (D10 decomposition).
#include "webserver.h"
#include "event_stream.h"
#include "routes_admin.h"
#include "routes_client.h"
#include "tls.h"
#include "core/tracked_mutex.h"
#include "core/types.h"

void openClientServer(HttpServers& servers) {
    std::string certPath;
    std::string keyPath;
    if (!ensureServerCert(certPath, keyPath)) {
        logMsg(LogLevel::ERR, "client", "Failed to generate TLS certificate; client API disabled");
        return;
    }
    servers.client.emplace(certPath.c_str(), keyPath.c_str());
    if (!servers.client->is_valid()) {
        logMsg(LogLevel::ERR, "client", "TLS server context invalid; client API disabled");
        servers.client.reset();
        return;
    }
    servers.client->new_task_queue = [] {
        return new httplib::ThreadPool(satellite::CLIENT_HTTP_BASE_THREADS,
                                       satellite::CLIENT_HTTP_MAX_THREADS);
    };
}

void stopHttpServers(HttpServers& servers) {
    stopHttpServer(servers.admin);
    if (servers.client) stopHttpServer(*servers.client);
}

// Admin server: web UI + admin API. Plain HTTP, 127.0.0.1, no auth.
void adminHttpThread(httplib::Server& server, const RouteServices& services,
                     const httplib::Server* clientApi) {
    ScopedThreadRole role(ThreadRole::HttpAdmin);
    registerAdminRoutes(server, services, clientApi);

    const int webPort = g_configStore->current()->webPort;
    logMsg(LogLevel::INFO, "web", "Admin web UI on 127.0.0.1:" + std::to_string(webPort));
    server.listen("127.0.0.1", webPort);
}

// Client API server: pairing + sessions + catalog. HTTPS (self-signed), 0.0.0.0.
void clientApiThread(httplib::SSLServer& server, const RouteServices& services) {
    ScopedThreadRole role(ThreadRole::HttpClient);
    registerClientRoutes(server, services);
    logMsg(LogLevel::INFO, "client",
           "Client API (HTTPS) on 0.0.0.0:" + std::to_string(DEFAULT_CLIENT_PORT));
    server.listen("0.0.0.0", DEFAULT_CLIENT_PORT);
}
