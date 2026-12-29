// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin API Server-Sent Events (/api/events) multiplexed stream tick & registration.
#include "net/routes_admin_internal.h"

#include "app/app_state.h"
#include "core/event_broadcaster.h"
#include "core/json.h"
#include "core/screen/screen_api.h"
#include "core/session_service.h"
#include "core/update_service.h"
#include "net/admin_json.h"
#include "net/event_stream.h"
#include "net/routes_common.h"
#include "net/screen_json.h"

#include <memory>
#include <string>

using satellite::buildSseStatusObject;
using satellite::buildUpdateJson;
using satellite::EventBroadcaster;
using satellite::jsonDump;
using satellite::serveEventStreams;
using satellite::sseEvent;
using satellite::StatusFields;

namespace satellite::net::admin_routes {

namespace {

uint64_t currentLogSeq() { return logWriter().recent().published(); }

std::string sseTick(const RouteServices& services) {
    SessionService& svc = services.svc;
    StatusFields f;
    f.backendAvailable = svc.isBackendAvailable();
    f.backend = backendJsonObj(probeBackend());
    readConfigStatus(f);
    readReceiverStatus(f);
    f.logSeq = currentLogSeq();

    std::string frame = sseEvent("status", jsonDump(buildSseStatusObject(f)));
    frame += sseEvent("connections", buildConnectionsJson(svc));
    frame += sseEvent("devices", buildDevicesJson(svc));
    if (services.updates != nullptr) {
        frame += sseEvent("update", buildUpdateJson(services.updates->snapshot()));
    }
    if (services.screen != nullptr) {
        frame += sseEvent(
            "screen", jsonDump(satellite::screen::screenOverviewJson(services.screen->overview())));
    }
    frame += sseEvent("pin", buildPinJson(services));
    frame += sseEvent("pairRequests", buildPairRequestsJson());
    return frame;
}

} // namespace

void registerAdminEventRoutes(httplib::Server& server, const RouteServices& services) {
    const auto streams =
        std::make_shared<EventBroadcaster>([services] { return sseTick(services); });
    serveEventStreams(server, "/api/events", streams);
}

} // namespace satellite::net::admin_routes
