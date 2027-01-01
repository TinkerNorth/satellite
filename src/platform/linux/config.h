// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/autostart_policy.h"
#include "core/config_io.h"
#include "globals.h"

// $XDG_CONFIG_HOME, or ~/.config. Not created.
std::string xdgConfigHome();

// $XDG_CACHE_HOME/satellite/updates, created on demand: where a downloaded
// release waits for its install.
std::string updateDownloadDir();

// The entry that starts Satellite at login (autostart_entry.cpp): whose it is, the person's switch
// for it, and what sets this Satellite's own right at a start, where the setting was saved as
// `isWanted`.
satellite::EntryOwner autoStartOwner();
void setAutoStart(bool enable);
void repairAutoStart(bool isWanted);

std::string getExeDir();
std::string getCurrentDate();
