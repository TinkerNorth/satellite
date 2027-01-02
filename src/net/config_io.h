// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/config_store.h"
#include "net/own_files.h"

#include <filesystem>
#include <string>

// Where the settings are, and beside them what lasts as long: the certificate, the machine's id,
// GameStream's pairings, the newest controller list. Nothing where the system names no folder.
std::filesystem::path configFolder();

// The settings on the disk, for a ConfigStore: nothing else loads or saves them.
class ConfigFile {
  public:
    ConfigFile();

    LoadedConfig load();
    // False as well where somebody else has written them since: load() has to have another look.
    bool save(const Config& cfg);

  private:
    std::filesystem::path path_;
    satellite::OwnFiles file_;
};

// The system's own, for the two above, as UTF-8 on every system. Empty where it names no folder.
std::string configPath();
