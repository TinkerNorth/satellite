// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "globals.h"

std::string configPath();

Config loadConfig();
bool saveConfig(const Config& cfg);

bool atomicWriteFile(const std::string& path, const std::string& bytes);

void setAutoStart(bool enable);
bool getAutoStart();

std::string getExeDir();
std::string getCurrentDate();
// The languages Windows speaks to this person, the first one first: "de-DE", "en-US".
std::vector<std::string> systemLanguages();
