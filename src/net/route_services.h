// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

class PinRotation;
class SessionService;
class UpdateService;
namespace satellite {
class ControllerDbService;
}
namespace satellite::screen {
class ScreenService;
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
    satellite::screen::ScreenService* screen = nullptr;
    // Opens the system's own page where recording the screen and the sound is permitted.
    // Null where the system asks for no such permission; the route then answers 503.
    void (*openScreenPermission)() = nullptr;
};
