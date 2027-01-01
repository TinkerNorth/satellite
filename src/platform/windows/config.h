// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/autostart_policy.h"
#include "core/config_io.h"
#include "globals.h"

// The entry that starts Satellite at login (run_entry.h): whose it is, the person's switch for it,
// and what sets this Satellite's own right at a start, where the setting was saved as `isWanted`.
satellite::EntryOwner autoStartOwner();
void setAutoStart(bool enable);
void repairAutoStart(bool isWanted);

std::string getExeDir();
std::string getCurrentDate();
// The languages Windows speaks to this person, the first one first: "de-DE", "en-US".
std::vector<std::string> systemLanguages();
