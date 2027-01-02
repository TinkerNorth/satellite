// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "app/app_state.h"
#include "net/route_services.h"

namespace httplib {
class Server;
}

// Registers the loopback admin surface (web UI mount, SPA fallbacks, /api/*
// admin routes, SSE) on `server`. Extracted from adminHttpThread (D10);
// webserver.cpp keeps server lifecycle (port, listen) only. Tests register
// the same routes on a loopback instance.
// `clientApi` is the client API's server, whose state the debug page reports;
// null where there is none.
void registerAdminRoutes(httplib::Server& server, const RouteServices& services,
                         const httplib::Server* clientApi);

// Tells all that goes by the settings that they are not `before` any more.
void tellOfNewSettings(const RouteServices& services, const Config& before, const Config& now);
