// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal helpers & sub-registrars shared across the split routes_admin_*.cpp files.
#pragma once

#include "net/routes_admin.h"
#include "net/status_json.h"

#include <string>

namespace satellite::net::admin_routes {

void readConfigStatus(satellite::StatusFields& f);
void readReceiverStatus(satellite::StatusFields& f);
void readWireStatus(satellite::StatusFields& f);
std::string buildPinJson(const RouteServices& services);
std::string buildPairRequestsJson();

void registerAdminSystemRoutes(httplib::Server& server, const RouteServices& services,
                               const httplib::Server* clientApi);
void registerAdminUpdateRoutes(httplib::Server& server, const RouteServices& services);
void registerAdminPairingRoutes(httplib::Server& server, const RouteServices& services);
void registerAdminScreenRoutes(httplib::Server& server, const RouteServices& services);
void registerAdminEventRoutes(httplib::Server& server, const RouteServices& services);

} // namespace satellite::net::admin_routes
