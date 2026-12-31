// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/config_io.h"

#include "core/config_json.h"
#include "core/file_util.h"
#include "core/tracked_mutex.h"

#include <string>
#include <system_error>

namespace {

// By its folder and its name, as everything that lies there.
std::filesystem::path configFile() { return configFolder() / "config.json"; }

} // namespace

Config loadConfig() {
    Config cfg;
    std::string content;
    if (satellite::readFileBytes(configFile(), content)) {
        satellite::parseConfigInto(content, cfg);
    }
    return cfg;
}

bool saveConfig(const Config& cfg) {
    blockingRegion("config.save");
    return atomicWriteFile(satellite::utf8FromPath(configFile()), satellite::serializeConfig(cfg));
}

bool configExists() {
    std::error_code ec;
    return std::filesystem::exists(configFile(), ec);
}

std::filesystem::path configFolder() {
    const std::filesystem::path folder = satellite::pathFromUtf8(configPath()).parent_path();
    return folder.empty() ? std::filesystem::path(".") : folder;
}
