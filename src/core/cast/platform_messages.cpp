// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/platform_messages.h"

#include "core/json.h"

#include <algorithm>
#include <utility>

namespace satellite::cast {

namespace {

bool hearsUs(const Json& app) {
    const auto spaces = app.find("namespaces");
    return spaces != app.end() && spaces->is_array() &&
           std::any_of(spaces->begin(), spaces->end(), [](const Json& space) {
               return space.is_object() && jsonStr(space, "name") == DISH_NAMESPACE;
           });
}

PlatformStatus readStatus(const Json& status) {
    PlatformStatus out;
    const auto apps = status.find("applications");
    if (apps == status.end() || !apps->is_array()) return out;
    for (const Json& app : *apps) {
        if (!app.is_object()) continue;
        if (jsonStr(app, "appId") != DISH_APP) {
            // A TV with nothing to do shows an app of its own.
            out.taken = out.taken || !jsonBool(app, "isIdleScreen");
            continue;
        }
        RunningApp dish{jsonStr(app, "sessionId"), jsonStr(app, "transportId"), hearsUs(app)};
        if (!dish.sessionId.empty() && !dish.transportId.empty()) out.app = std::move(dish);
    }
    return out;
}

} // namespace

std::string platformStatusRequest(uint32_t requestId) {
    return jsonDump({{"type", "GET_STATUS"}, {"requestId", requestId}});
}

std::string launchRequest(uint32_t requestId) {
    return jsonDump({{"type", "LAUNCH"}, {"requestId", requestId}, {"appId", DISH_APP}});
}

std::string stopAppRequest(uint32_t requestId, std::string_view sessionId) {
    return jsonDump({{"type", "STOP"}, {"requestId", requestId}, {"sessionId", sessionId}});
}

PlatformSaid readPlatformSaid(const std::string& text) {
    Json said;
    if (!jsonParse(text, said) || !said.is_object()) return {};
    const std::string type = jsonStr(said, "type");
    if (type == "RECEIVER_STATUS") {
        const auto status = said.find("status");
        if (status == said.end() || !status->is_object()) return {};
        return readStatus(*status);
    }
    if (type == "LAUNCH_STATUS") {
        if (jsonStr(said, "status") != "USER_PENDING_AUTHORIZATION") return {};
        return LaunchWaits{};
    }
    if (type == "LAUNCH_ERROR") {
        return LaunchFailed{jsonStr(said, "extendedError") == "USER_NOT_ALLOWED"};
    }
    if (type == "INVALID_REQUEST") return RequestRefused{};
    return {};
}

bool isOfType(const std::string& text, std::string_view type) {
    Json said;
    return jsonParse(text, said) && said.is_object() && jsonStr(said, "type") == type;
}

} // namespace satellite::cast
