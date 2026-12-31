// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/config_io.h"
#include "globals.h"

// Auto-start via macOS SMAppService (signed .app on macOS 13+) or LaunchAgents.
void setAutoStart(bool enable);
bool getAutoStart();

#ifdef SATELLITE_BUILD_TESTS
void setMainAppLoginItemHooksForTest(bool (*setFn)(bool), bool (*getFn)(bool&));
#endif

std::string getExeDir();
std::string getCurrentDate();
