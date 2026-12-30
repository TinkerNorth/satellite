// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "app/app_state.h"
#include "net/http_lifecycle.h"
#include "net/net_compat.h"
#include "net/route_services.h"

#include <optional>

// The two HTTP servers, owned by the composition root for the whole run. The
// client API's is absent when no TLS certificate could be made or loaded.
struct HttpServers {
    httplib::Server admin;
    std::optional<httplib::SSLServer> client;
};

// Builds the client API's server over the TLS certificate beside the config,
// making the certificate on first use. Leaves `servers.client` empty, and says
// why in the log, when that fails.
void openClientServer(HttpServers& servers);

// Stops both servers wherever their threads are, so the threads can be joined.
void stopHttpServers(HttpServers& servers);

// Each runs one server until it is stopped. `clientApi` is what the admin
// surface reports as the client API; null when that server is absent.
void adminHttpThread(httplib::Server& server, const RouteServices& services,
                     const httplib::Server* clientApi);
void clientApiThread(httplib::SSLServer& server, const RouteServices& services);
