// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "core/config_io.h"
#include "globals.h"

void setAutoStart(bool enable);
bool getAutoStart();

std::string getExeDir();
std::string getCurrentDate();
// The languages Windows speaks to this person, the first one first: "de-DE", "en-US".
std::vector<std::string> systemLanguages();
