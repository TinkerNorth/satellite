// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/config_io.h"
#include "globals.h"

// Auto-start via macOS SMAppService (signed .app on macOS 13+) or LaunchAgents.
void setAutoStart(bool enable);
bool getAutoStart();

std::string getExeDir();
std::string getCurrentDate();
