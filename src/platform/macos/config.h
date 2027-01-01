// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/autostart_policy.h"
#include "core/config_io.h"
#include "globals.h"

// The entry that starts Satellite at login: the system's own login item for a signed .app on macOS
// 13+, a LaunchAgent for every other. Whose it is, the person's switch for it, and what sets this
// Satellite's own right at a start, where the setting was saved as `isWanted`.
satellite::EntryOwner autoStartOwner();
void setAutoStart(bool enable);
void repairAutoStart(bool isWanted);

std::string getExeDir();
std::string getCurrentDate();
