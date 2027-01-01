// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/file_notice.h"

#include <functional>
#include <string>
#include <vector>

class PinRotation;
class SessionService;
class UpdateService;
namespace satellite {
class ConfigEffects;
class ControllerDbService;
class IGameStreamHostPort;
} // namespace satellite
namespace satellite::screen {
class IScreenServiceApi;
}

// What the HTTP surfaces serve, given when the routes are registered and fixed
// for the server's life. The composition root owns each of these and joins the
// server threads before any of them is destroyed.
struct RouteServices {
    SessionService& svc;
    PinRotation& pins;
    // Null where no updater is wired; the update routes answer 503.
    UpdateService* updates = nullptr;
    // Null until it is loaded; production loads it before either server starts.
    satellite::ControllerDbService* controllerDb = nullptr;
    // Null where nothing can show the screen; its client routes then refuse everyone.
    satellite::screen::IScreenServiceApi* screen = nullptr;
    // Opens the system's own page where recording the screen and the sound is permitted.
    // Null where the system asks for no such permission; the route then answers 503.
    void (*openScreenPermission)() = nullptr;
    // Optional clean-room GameStream LAN compatibility host (off by default).
    satellite::IGameStreamHostPort* gamestream = nullptr;
    // Optional SHA-256 hex fingerprint of the client HTTPS server certificate,
    // used to bind QR pairing URIs and SPAKE2+ channel bindings without forcing
    // route-unit tests to link OpenSSL TLS server state.
    std::function<std::string()> certFingerprint{};
    // Whether crash reports are sent. Null: never.
    bool (*crashReporting)() = nullptr;
    // What a change of the settings does outside of them. Null: nothing.
    satellite::ConfigEffects* effects = nullptr;
    // Puts the PC to sleep, or answers false where the system refuses.
    // Null where nothing can; the route then answers 500.
    bool (*sleep)() = nullptr;
    // What whoever sits at the PC has to know about Satellite's own files. Null: nothing.
    std::function<std::vector<satellite::FileNotice>()> fileNotices{};
};
