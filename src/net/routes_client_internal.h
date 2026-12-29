// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal auth & sub-registrar helpers shared across the split routes_client_*.cpp files.
#pragma once

#include "net/routes_client.h"
#include "net/routes_common.h"
#include "core/types.h"

#include <string>

namespace satellite::net::client_routes {

struct ClientAuth {
    std::string deviceId;
    PairedDevice device;
    CryptoKey pairingKey{};
};

bool clientAuthed(const httplib::Request& req, httplib::Response& res, ClientAuth& out);
bool protocolVersionOk(const std::string& body, httplib::Response& res, long& pv);

void registerClientPairRoutes(httplib::Server& server, const RouteServices& services);
void registerClientSessionRoutes(httplib::Server& server, const RouteServices& services);
void registerClientCatalogRoutes(httplib::Server& server, const RouteServices& services);
void registerClientScreenRoutes(httplib::Server& server, const RouteServices& services);

} // namespace satellite::net::client_routes
