// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

#include <string>

namespace satellite::app {
class RuntimeHost;
}

// The runtime's services back the menu items and must outlive the run loop.
void addTrayIcon(satellite::app::RuntimeHost& runtime);
void removeTrayIcon();
void requestTrayRefresh();
void notifyPairRequestMac(const std::string& deviceId);
