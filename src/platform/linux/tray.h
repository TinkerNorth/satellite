// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

#include <string>

class SessionService;
class UpdateService;

// True if the tray icon was created and the GTK loop is usable; false on
// headless/non-tray builds, where the caller runs a sigwait loop instead.
// `updates` and `sessions` back the menu items and must outlive the GTK loop.
bool addTrayIcon(UpdateService& updates, SessionService& sessions);
void removeTrayIcon();
void requestTrayRefresh();
void notifyPairRequestLinux(const std::string& deviceId);
