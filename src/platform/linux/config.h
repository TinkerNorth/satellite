// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/config_io.h"
#include "globals.h"

// $XDG_CACHE_HOME/satellite/updates, created on demand: where a downloaded
// release waits for its install.
std::string updateDownloadDir();

// Auto-start via an XDG autostart .desktop file.
void setAutoStart(bool enable);
bool getAutoStart();

std::string getExeDir();
std::string getCurrentDate();
