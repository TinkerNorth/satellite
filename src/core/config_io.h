// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

#include <filesystem>
#include <string>

Config loadConfig();
bool saveConfig(const Config& cfg);
bool configExists();

// Where the settings are, and beside them what lasts as long: the certificate, the machine's id,
// GameStream's pairings, the newest controller list.
std::filesystem::path configFolder();

// The system's own two, for the four above. The path is UTF-8 on every system.
std::string configPath();
bool atomicWriteFile(const std::string& path, const std::string& bytes);
