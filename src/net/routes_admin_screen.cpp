// SPDX-License-Identifier: LGPL-3.0-or-later

// Admin API screen, Cast, roster, display-restore, self-check & permission endpoints.
#include "net/routes_admin_internal.h"

#include "app/app_state.h"
#include "config.h"
#include "core/json.h"
#include "core/screen/screen_api.h"
#include "net/routes_common.h"
#include "net/screen_json.h"

#include <cstdlib>
#include <string>

using satellite::Json;
using satellite::jsonBool;
using satellite::jsonDump;
using satellite::JsonOut;
using satellite::jsonStr;

using Request = httplib::Request;
using Response = httplib::Response;

namespace satellite::net::admin_routes {

namespace {

void replyNoScreen(Response& res) { replyError(res, 503, "screen unavailable"); }

void replyScreenOverview(satellite::screen::IScreenServiceApi& screen, Response& res) {
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(screen.overview())));
}

void screenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyScreenOverview(*screen, res);
}

void stopScreenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    screen->stopShowing();
    logMsg(LogLevel::INFO, "screen", "The operator stopped the picture and the sound");
    replyScreenOverview(*screen, res);
}

void restoreDisplaysRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    if (g_configStore) {
        g_configStore->update([](Config& cfg) {
            if (!cfg.screenBlankPhysicalMonitors) return false;
            cfg.screenBlankPhysicalMonitors = false;
            return true;
        });
    }
    const satellite::screen::ScreenOverview ov = screen->restorePhysicalDisplays();
    screen->settingsChanged();
    logMsg(LogLevel::INFO, "screen", "The operator restored physical displays");
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(ov)));
}

void confirmBlankMonitorsRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(screen->confirmBlankMonitors())));
}

void chooseScreenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenOverviewJson(screen->chooseScreen())));
}

void checkScreenRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::screenCheckJson(screen->check())));
}

void screenTargetsAdminRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    replyJson(res, jsonDump(satellite::screen::castTargetsJson(screen->castTargets(0U))));
}

void screenCastAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                          Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const Json body = parseBody(req.body);
    const std::string target = jsonStr(body, "target");
    if (target.empty()) {
        replyError(res, 400, "missing target");
        return;
    }
    const bool sound = jsonBool(body, "sound", true);
    satellite::cast::StreamOverlayMode overlay = satellite::cast::StreamOverlayMode::Off;
    if (body.contains("overlay") && body["overlay"].is_string()) {
        if (const auto parsed = satellite::cast::parseStreamOverlayMode(jsonStr(body, "overlay"))) {
            overlay = *parsed;
        }
    }
    if (!screen->overview().allowed) {
        replyError(res, 403, "screen_disabled");
        return;
    }
    if (!screen->startCastAdmin(target, sound, overlay)) {
        replyError(res, 404, "unknown target");
        return;
    }
    replyScreenOverview(*screen, res);
}

void screenOverlayAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                             Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    Json body;
    satellite::cast::StreamOverlayMode mode = satellite::cast::StreamOverlayMode::Off;
    if (!satellite::jsonRequestBody(req.body, body) ||
        !satellite::screen::parseOverlayRequest(body, mode)) {
        replyError(res, 400, "overlay must be off, intro or pinned");
        return;
    }
    const bool applied = screen->setCastOverlay(mode);
    JsonOut j;
    j["ok"] = true;
    j["overlay"] = satellite::cast::streamOverlayModeName(mode);
    j["appliedToCast"] = applied;
    replyJson(res, jsonDump(j));
}

void deleteStreamAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                            Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const uint32_t streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    const auto out = screen->deleteStreamV8({}, DeviceRole::Admin, streamId, false);
    if (out.error != satellite::screen::DomainError::None) {
        replyError(res, 404, "stream not found");
        return;
    }
    replyScreenOverview(*screen, res);
}

void streamInputPolicyAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                                 Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const auto streamId =
        static_cast<uint32_t>(std::strtoul(req.matches[1].str().c_str(), nullptr, 10));
    const Json body = parseBody(req.body);
    const auto parsed = satellite::screen::parseInputControlMode(jsonStr(body, "inputPolicy"));
    if (!parsed) {
        replyError(res, 400, "inputPolicy must be interactive, gamepad_only or view_only");
        return;
    }
    const auto err = screen->setStreamInputPolicy({}, DeviceRole::Admin, streamId, *parsed);
    if (err != satellite::screen::DomainError::None) {
        replyError(res, 404, "stream not found");
        return;
    }
    replyScreenOverview(*screen, res);
}

void refreshAppsAdminRoute(satellite::screen::IScreenServiceApi* screen, Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    (void)screen->refreshAppsNow();
    replyScreenOverview(*screen, res);
}

void panicMuteAdminRoute(satellite::screen::IScreenServiceApi* screen, const Request& req,
                         Response& res) {
    if (screen == nullptr) {
        replyNoScreen(res);
        return;
    }
    const Json body = parseBody(req.body);
    const bool muted = jsonBool(body, "muted", true);
    (void)screen->setPanicMuteGuests(DeviceRole::Admin, muted);
    replyScreenOverview(*screen, res);
}

void openScreenPermissionRoute(void (*open)(), Response& res) {
    if (open == nullptr) {
        replyError(res, 503, "system settings unavailable");
        return;
    }
    open();
    JsonOut ok;
    ok["ok"] = true;
    replyJson(res, jsonDump(ok));
}

} // namespace

void registerAdminScreenRoutes(httplib::Server& server, const RouteServices& services) {
    satellite::screen::IScreenServiceApi* const screen = services.screen;
    server.Get("/api/screen",
               [screen](const Request&, Response& res) { screenRoute(screen, res); });
    server.Get("/api/screen/targets",
               [screen](const Request&, Response& res) { screenTargetsAdminRoute(screen, res); });
    server.Post("/api/screen/cast", [screen](const Request& req, Response& res) {
        screenCastAdminRoute(screen, req, res);
    });
    server.Post("/api/screen/overlay", [screen](const Request& req, Response& res) {
        screenOverlayAdminRoute(screen, req, res);
    });
    server.Delete(R"(/api/screen/streams/(\d+))", [screen](const Request& req, Response& res) {
        deleteStreamAdminRoute(screen, req, res);
    });
    server.Post(R"(/api/screen/streams/(\d+)/input-policy)",
                [screen](const Request& req, Response& res) {
                    streamInputPolicyAdminRoute(screen, req, res);
                });
    server.Post("/api/screen/roster/panic-mute", [screen](const Request& req, Response& res) {
        panicMuteAdminRoute(screen, req, res);
    });
    server.Post("/api/screen/stop",
                [screen](const Request&, Response& res) { stopScreenRoute(screen, res); });
    server.Post("/api/screen/apps/refresh",
                [screen](const Request&, Response& res) { refreshAppsAdminRoute(screen, res); });
    server.Post("/api/screen/restore-displays",
                [screen](const Request&, Response& res) { restoreDisplaysRoute(screen, res); });
    server.Post("/api/screen/confirm-blank-monitors", [screen](const Request&, Response& res) {
        confirmBlankMonitorsRoute(screen, res);
    });
    server.Post("/api/screen/confirm-blanking", [screen](const Request&, Response& res) {
        confirmBlankMonitorsRoute(screen, res);
    });
    server.Post("/api/screen/choose-screen",
                [screen](const Request&, Response& res) { chooseScreenRoute(screen, res); });
    server.Post("/api/screen/selftest",
                [screen](const Request&, Response& res) { checkScreenRoute(screen, res); });
    server.Post("/api/screen/open-system-settings",
                [open = services.openScreenPermission](const Request&, Response& res) {
                    openScreenPermissionRoute(open, res);
                });
}

} // namespace satellite::net::admin_routes
