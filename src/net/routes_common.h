// SPDX-License-Identifier: LGPL-3.0-or-later

// Helpers shared by BOTH route surfaces (routes_admin.cpp and
// routes_client.cpp), extracted verbatim from webserver.cpp in the D10
// decomposition. Anything used by only one surface stays file-static there.
#pragma once

#include "core/catalog.h"
#include "core/controller_db.h"
#include "core/diagnostics_bundle.h"
#include "core/gamepad_backend.h"
#include "core/json.h"
#include "httplib.h"

#include <memory>
#include <string>
#include <vector>

namespace satellite {
class ControllerDbService;
}
class PinRotation;
class SessionService;

// The one content type every API route answers with (LIVE-SAT-9: explicit UTF-8).
inline constexpr const char* JSON_MIME = "application/json; charset=utf-8";

void replyJson(httplib::Response& res, const std::string& body);

// {"ok":true}: the answer to a command with nothing else to report.
void replyOk(httplib::Response& res);

// {"error":message} with the status that classifies it.
void replyError(httplib::Response& res, int status, const std::string& message);

// Lenient body parse: anything but a JSON object collapses to {}.
satellite::Json parseBody(const std::string& body);

std::string readFile(const std::string& path);

// Web UI keys all backend-status copy off (id, errorCode).
satellite::JsonOut backendJsonObj(const BackendStatus& s);

std::string buildBackendJson(const BackendStatus& s);
std::string buildBackendJson();

// The /api/backend/status body: the singular object extended with the
// per-host `backends` array (registry identity + live availability).
satellite::JsonOut buildBackendStatusJsonObj();
std::string buildBackendStatusJson();

// Static facts that shape the catalog, folded over the host's enumerated
// backends via the registry — not their live health (the catalog only changes
// on server upgrade; live health is /api/server/capabilities).
satellite::CatalogBackendTraits catalogBackendTraits();

// GET /api/server/capabilities: CURRENT dynamic state (the static
// what-exists layer is /api/catalog). Served by both the admin and the
// client API servers.
satellite::JsonOut
buildCapabilitiesJsonObj(const HostMediaSupport& media,
                         const satellite::HostMediaCapabilities* mediaCaps = nullptr);
std::string buildCapabilitiesJson(const HostMediaSupport& media,
                                  const satellite::HostMediaCapabilities* mediaCaps = nullptr);

// The active controller database, or an empty one before it is loaded.
std::shared_ptr<const satellite::ControllerDbSnapshot>
activeControllerDb(const satellite::ControllerDbService* controllerDb);

// This host's name and its first label, for the diagnostics documents to
// replace; empty when the host has none.
std::vector<std::string> machineNames();

// The recent log ring, oldest first, as the diagnostics documents read it.
std::vector<satellite::DiagnosticsLogLine> recentLogLines();

struct UnpairDeviceOutcome {
    bool wasPaired = false;
    int sessionsClosed = 0;
};

// Complete Forget-Device sequence for a native paired device:
//   1. Removes the device (and wipes its sharedKeyHex) from ConfigStore FIRST
//      so no concurrent request can re-authenticate while teardown runs.
//   2. Purges any pending Path-B reverse-pair request and staged SPAKE2+ state.
//   3. Closes active sessions (and clears ScreenService device/ended state even
//      when the device has no open session).
UnpairDeviceOutcome unpairDeviceComplete(SessionService& svc, PinRotation& pins,
                                         const std::string& deviceId);
