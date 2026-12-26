// SPDX-License-Identifier: LGPL-3.0-or-later

// What this PC and the platform of a Cast device say to each other: that a link is wanted,
// alive or over, and which app runs. The platform goes by "receiver-0"; an app that runs
// is spoken to at a transport of its own.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace satellite::cast {

inline constexpr std::string_view PLATFORM = "receiver-0";
// Who proves itself, before anybody else may speak on the link.
inline constexpr std::string_view FIRST_SENDER = "sender-0";

inline constexpr std::string_view AUTH_NAMESPACE = "urn:x-cast:com.google.cast.tp.deviceauth";
inline constexpr std::string_view CONNECTION_NAMESPACE = "urn:x-cast:com.google.cast.tp.connection";
inline constexpr std::string_view HEARTBEAT_NAMESPACE = "urn:x-cast:com.google.cast.tp.heartbeat";
inline constexpr std::string_view PLATFORM_NAMESPACE = "urn:x-cast:com.google.cast.receiver";
inline constexpr std::string_view DISH_NAMESPACE = "urn:x-cast:com.tinkernorth.dish";

// The Dish receiver, as Google's developer console knows it.
inline constexpr std::string_view DISH_APP = "504F4E7F";

// ---- Said ---------------------------------------------------------------------------

inline constexpr std::string_view CONNECT = R"({"type":"CONNECT"})";
inline constexpr std::string_view CLOSE = R"({"type":"CLOSE"})";
inline constexpr std::string_view PING = R"({"type":"PING"})";
inline constexpr std::string_view PONG = R"({"type":"PONG"})";

std::string platformStatusRequest(uint32_t requestId);
std::string launchRequest(uint32_t requestId);
std::string stopAppRequest(uint32_t requestId, std::string_view sessionId);

// ---- Heard --------------------------------------------------------------------------

// The Dish receiver, running on the device.
struct RunningApp {
    std::string sessionId;   // to stop it by
    std::string transportId; // to speak to it at
    bool speaks = false;     // it has opened its namespace, so it hears what is sent there
    bool operator==(const RunningApp&) const = default;
};

struct PlatformStatus {
    std::optional<RunningApp> app;
    bool taken = false; // another app runs that somebody started
};
// The device asks the person at the TV whether this PC may.
struct LaunchWaits {};
struct LaunchFailed {
    bool refused = false; // by that person
};
// The answer to something the device cannot do, as to stop an app that is gone.
struct RequestRefused {};

// Nothing for what this PC does not act on, or cannot read.
using PlatformSaid =
    std::variant<std::monostate, PlatformStatus, LaunchWaits, LaunchFailed, RequestRefused>;
PlatformSaid readPlatformSaid(const std::string& text);

// Whether `text` is an object of this `type`: "CLOSE", "PING".
bool isOfType(const std::string& text, std::string_view type);

} // namespace satellite::cast
