// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

#include <string>

class UpdateService;

// True if the tray icon was created and the GTK loop is usable; false on
// headless/non-tray builds, where the caller runs a sigwait loop instead.
// `updates` backs the update item and must outlive the GTK loop.
bool addTrayIcon(UpdateService& updates);
void removeTrayIcon();
void notifyPairRequestLinux(const std::string& deviceId);
