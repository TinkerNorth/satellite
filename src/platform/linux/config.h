// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

std::string configPath();

// $XDG_CACHE_HOME/satellite/updates, created on demand: where a downloaded
// release waits for its install.
std::string updateDownloadDir();

Config loadConfig();
bool saveConfig(const Config& cfg);

bool atomicWriteFile(const std::string& path, const std::string& bytes);

// Auto-start via an XDG autostart .desktop file.
void setAutoStart(bool enable);
bool getAutoStart();

std::string getExeDir();
std::string getCurrentDate();
