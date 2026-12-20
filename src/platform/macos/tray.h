// SPDX-License-Identifier: LGPL-3.0-or-later
// Kept header-compatible with the Win32 tray module.
#pragma once
#include "globals.h"

#include <string>

class SessionService;
class UpdateService;

// `updates` and `sessions` back the menu items and must outlive the run loop.
void addTrayIcon(UpdateService& updates, SessionService& sessions);
void removeTrayIcon();
void requestTrayRefresh();
void notifyPairRequestMac(const std::string& deviceId);
