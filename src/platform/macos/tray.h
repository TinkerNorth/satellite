// SPDX-License-Identifier: LGPL-3.0-or-later
// Kept header-compatible with the Win32 tray module.
#pragma once
#include "globals.h"

#include <string>

class SessionService;
class UpdateService;
namespace satellite::screen {
class ScreenService;
}

// The services back the menu items and must outlive the run loop.
void addTrayIcon(UpdateService& updates, SessionService& sessions,
                 satellite::screen::ScreenService& screen);
void removeTrayIcon();
void requestTrayRefresh();
void notifyPairRequestMac(const std::string& deviceId);
