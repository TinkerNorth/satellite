// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

#include <string>

class SessionService;
class UpdateService;
namespace satellite::screen {
class ScreenService;
}

// True if the tray icon was created and the GTK loop is usable; false on
// headless/non-tray builds, where the caller runs a sigwait loop instead.
// The services back the menu items and must outlive the GTK loop.
bool addTrayIcon(UpdateService& updates, SessionService& sessions,
                 satellite::screen::ScreenService& screen);
void removeTrayIcon();
void requestTrayRefresh();
void notifyPairRequestLinux(const std::string& deviceId);
