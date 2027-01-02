// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "app/app_state.h"
#include "core/file_notice.h"
#include "net/http_lifecycle.h"
#include "net/net_compat.h"
#include "net/route_services.h"

#include <optional>
#include <string>

// The two HTTP servers, owned by the composition root for the whole run. The
// client API's has no certificate until openClientServer() gives it one.
struct HttpServers {
    httplib::Server admin;
    httplib::SSLServer client{
        httplib::tls::ContextSetupCallback([](httplib::tls::ctx_t) { return true; })};
    std::string clientCertSha256;
};

struct ClientServerStart {
    bool isReady = false; // clientApiThread may run
    std::optional<satellite::FileNotice> notice;
};

// Gives the client API's server the certificate beside the config, made on first use. Not ready
// while that cannot be read: with any other, every paired device would take this PC for a stranger.
ClientServerStart openClientServer(HttpServers& servers);

// The fingerprint of the certificate that the client API is being served with. Empty while it is
// not. Used for QR pairing URI pinning (`fp=`) and SPAKE2+ channel binding.
std::string clientCertSha256Hex(const HttpServers& servers);

// Stops both servers wherever their threads are, so the threads can be joined.
void stopHttpServers(HttpServers& servers);

// Each runs one server until it is stopped. `clientApi` is what the admin surface reports as the
// client API.
void adminHttpThread(httplib::Server& server, const RouteServices& services,
                     const httplib::Server* clientApi);
void clientApiThread(httplib::SSLServer& server, const RouteServices& services);
