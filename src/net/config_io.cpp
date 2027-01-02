// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/config_io.h"

#include "core/config_json.h"
#include "core/file_util.h"
#include "core/tracked_mutex.h"

#include <system_error>

using satellite::OwnFiles;

std::filesystem::path configFolder() {
    const std::string settings = configPath();
    if (settings.empty()) return {};
    // SATELLITE_CONFIG_DIR may name one of the current folder.
    std::error_code ignored;
    return std::filesystem::absolute(satellite::pathFromUtf8(settings), ignored).parent_path();
}

ConfigFile::ConfigFile() : path_(configFolder() / "config.json"), file_({{path_}}) {}

LoadedConfig ConfigFile::load() {
    const OwnFiles::Found found = file_.read([](const OwnFiles::Contents& contents) {
        Config any;
        return satellite::parseConfigInto(contents.front().view(), any);
    });
    LoadedConfig out;
    if (!found.contents.empty()) {
        satellite::parseConfigInto(found.contents.front().view(), out.config);
    }
    out.from = found.from;
    out.file = found.file;
    out.isSettled = file_.isSettled();
    out.path = satellite::utf8FromPath(found.keptAs.empty() ? path_ : found.keptAs);
    return out;
}

bool ConfigFile::save(const Config& cfg) {
    blockingRegion("config.save");
    std::string serialized = satellite::serializeConfig(cfg);
    return file_.save({satellite::SecretText::takeAndWipe(serialized)});
}
