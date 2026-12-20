// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

std::string configPath();

Config loadConfig();
bool saveConfig(const Config& cfg);

bool atomicWriteFile(const std::string& path, const std::string& bytes);

// Auto-start via macOS SMAppService (signed .app on macOS 13+) or LaunchAgents.
void setAutoStart(bool enable);
bool getAutoStart();

#ifdef SATELLITE_BUILD_TESTS
void setMainAppLoginItemHooksForTest(bool (*setFn)(bool), bool (*getFn)(bool&));
#endif

std::string getExeDir();
std::string getCurrentDate();
