// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin API version & software-update lifecycle endpoints.
#include "net/routes_admin_internal.h"

#include "app/app_state.h"
#include "core/json.h"
#include "core/update_service.h"
#include "core/update_types.h"
#include "core/version.h"
#include "net/routes_common.h"

#include <string>

using satellite::buildUpdateJson;
using satellite::Json;
using satellite::jsonBool;
using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonStr;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::admin_routes {

namespace {

UpdateService* updaterOr503(UpdateService* updates, Response& res) {
    if (updates == nullptr) replyError(res, 503, "updater not initialized");
    return updates;
}

void replyUpdateSnapshot(Response& res, const UpdateService& updater) {
    replyJson(res, buildUpdateJson(updater.snapshot()));
}

void versionRoute(const UpdateService* updates, const Request&, Response& res) {
    JsonOut j;
    j["version"] = SATELLITE_VERSION;
    j["platformId"] = (updates != nullptr) ? updates->snapshot().platformId : "unknown";
    replyJson(res, jsonDump(j));
}

void updatesStatusRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) replyUpdateSnapshot(res, *updater);
}

void updatesCheckRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestCheck(/*userInitiated=*/true);
        replyUpdateSnapshot(res, *updater);
    }
}

void updatesDownloadRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestDownload();
        replyUpdateSnapshot(res, *updater);
    }
}

void updatesRepairRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestRepair();
        replyUpdateSnapshot(res, *updater);
    }
}

void updatesInstallRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestInstall();
        replyUpdateSnapshot(res, *updater);
    }
}

void updatesRetryRoute(UpdateService* updates, const Request&, Response& res) {
    if (UpdateService* updater = updaterOr503(updates, res)) {
        updater->requestRetry();
        replyUpdateSnapshot(res, *updater);
    }
}

void updatesCancelRoute(UpdateService* updates, const Request&, Response& res) {
    if (updates == nullptr) {
        replyOk(res);
        return;
    }
    updates->cancelInFlight();
    replyUpdateSnapshot(res, *updates);
}

void updatesDismissRoute(UpdateService* updates, const Request&, Response& res) {
    if (updates == nullptr) {
        replyOk(res);
        return;
    }
    updates->dismiss();
    replyUpdateSnapshot(res, *updates);
}

void updatesSkipRoute(UpdateService* updates, const Request& req, Response& res) {
    const std::string v = jsonStr(parseBody(req.body), "version");
    if (v.empty() || updates == nullptr) {
        replyError(res, 400, "missing version");
        return;
    }
    updates->skipVersion(v);
    replyUpdateSnapshot(res, *updates);
}

void updatesPreferencesRoute(UpdateService* updates, const Request& req, Response& res) {
    UpdateService* const updater = updaterOr503(updates, res);
    if (updater == nullptr) return;
    const Json body = parseBody(req.body);
    std::string channel = jsonStr(body, "channel");
    if (channel.empty()) channel = UPDATE_CHANNEL_STABLE;
    const bool autoCheck = jsonBool(body, "autoCheck");
    const bool autoDownload = jsonBool(body, "autoDownload");
    const bool autoInstall = jsonBool(body, "autoInstall");
    updater->updatePreferences(channel, autoCheck, autoDownload, autoInstall);
    logMsg(LogLevel::INFO, "web",
           "Update prefs: channel=" + channel + " autoCheck=" + (autoCheck ? "true" : "false") +
               " autoDownload=" + (autoDownload ? "true" : "false") +
               " autoInstall=" + (autoInstall ? "true" : "false"));
    replyUpdateSnapshot(res, *updater);
}

} // namespace

void registerAdminUpdateRoutes(httplib::Server& server, const RouteServices& services) {
    UpdateService* const updates = services.updates;
    server.Get("/api/version",
               [updates](const Request& req, Response& res) { versionRoute(updates, req, res); });
    server.Get("/api/updates/status", [updates](const Request& req, Response& res) {
        updatesStatusRoute(updates, req, res);
    });
    server.Post("/api/updates/check", [updates](const Request& req, Response& res) {
        updatesCheckRoute(updates, req, res);
    });
    server.Post("/api/updates/download", [updates](const Request& req, Response& res) {
        updatesDownloadRoute(updates, req, res);
    });
    server.Post("/api/updates/repair", [updates](const Request& req, Response& res) {
        updatesRepairRoute(updates, req, res);
    });
    server.Post("/api/updates/install", [updates](const Request& req, Response& res) {
        updatesInstallRoute(updates, req, res);
    });
    server.Post("/api/updates/retry", [updates](const Request& req, Response& res) {
        updatesRetryRoute(updates, req, res);
    });
    server.Post("/api/updates/cancel", [updates](const Request& req, Response& res) {
        updatesCancelRoute(updates, req, res);
    });
    server.Post("/api/updates/skip", [updates](const Request& req, Response& res) {
        updatesSkipRoute(updates, req, res);
    });
    server.Post("/api/updates/dismiss", [updates](const Request& req, Response& res) {
        updatesDismissRoute(updates, req, res);
    });
    server.Post("/api/updates/preferences", [updates](const Request& req, Response& res) {
        updatesPreferencesRoute(updates, req, res);
    });
}

} // namespace satellite::net::admin_routes
