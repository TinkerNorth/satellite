// SPDX-License-Identifier: LGPL-3.0-or-later

// Server lifecycle + wiring ONLY. Route handlers live in routes_admin.cpp
// (loopback web UI + admin API) and routes_client.cpp (sender-facing HTTPS
// API), with the helpers both share in routes_common.cpp (D10 decomposition).
#include "webserver.h"
#include "event_stream.h"
#include "routes_admin.h"
#include "routes_client.h"
#include "core/file_util.h"
#include "core/tracked_mutex.h"
#include "core/types.h"
#include "net/config_io.h"
#include "net/tls.h"

#include <openssl/crypto.h>

ClientServerStart openClientServer(HttpServers& servers) {
    using satellite::FileTrouble;
    const std::filesystem::path folder = configFolder();
    satellite::net::OwnCertificate own =
        satellite::net::ownCertificate(folder, "server", "satellite");
    const std::string path =
        satellite::utf8FromPath(own.keptAs.empty() ? folder / "server-cert.pem" : own.keptAs);
    if (!own.pair) return {false, satellite::FileNotice{FileTrouble::CertificateUnread, path}};

    std::string& key = own.pair->keyPem;
    const bool isTaken = servers.client.update_certs_pem(own.pair->certPem.c_str(), key.c_str());
    OPENSSL_cleanse(key.data(), key.size());
    if (!isTaken) {
        logMsg(LogLevel::ERR, "client", "TLS server context invalid; client API disabled");
        return {};
    }
    servers.clientCertSha256 = satellite::net::certSha256Hex(own.pair->certPem);
    servers.client.new_task_queue = [] {
        return new httplib::ThreadPool(satellite::CLIENT_HTTP_BASE_THREADS,
                                       satellite::CLIENT_HTTP_MAX_THREADS);
    };
    // On a first start there is nobody yet to ask about it.
    const bool isNews = own.isNew && !g_configStore->current()->pairedDevices.empty();
    if (!isNews) return {true, std::nullopt};
    return {true, satellite::FileNotice{FileTrouble::CertificateNew, path}};
}

std::string clientCertSha256Hex(const HttpServers& servers) {
    return servers.client.is_running() ? servers.clientCertSha256 : std::string();
}

void stopHttpServers(HttpServers& servers) {
    stopHttpServer(servers.admin);
    stopHttpServer(servers.client);
}

// Admin server: web UI + admin API. Plain HTTP, 127.0.0.1, no auth.
void adminHttpThread(httplib::Server& server, const RouteServices& services,
                     const httplib::Server* clientApi) {
    ScopedThreadRole role(ThreadRole::HttpAdmin);
    registerAdminRoutes(server, services, clientApi);

    logMsg(LogLevel::INFO, "web", "Admin web UI on 127.0.0.1:" + std::to_string(g_webPort));
    server.listen("127.0.0.1", g_webPort);
}

// Client API server: pairing + sessions + catalog. HTTPS (self-signed), 0.0.0.0.
void clientApiThread(httplib::SSLServer& server, const RouteServices& services) {
    ScopedThreadRole role(ThreadRole::HttpClient);
    registerClientRoutes(server, services);
    logMsg(LogLevel::INFO, "client",
           "Client API (HTTPS) on 0.0.0.0:" + std::to_string(DEFAULT_CLIENT_PORT));
    server.listen("0.0.0.0", DEFAULT_CLIENT_PORT);
}
