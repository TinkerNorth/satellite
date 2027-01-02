// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "config_posix.h"
#include "core/xdg_base_dir.h"

#include <unistd.h>

#include <climits>
#include <cstdlib>

std::string xdgConfigHome() {
    return satellite::xdgBaseDir(getenv("XDG_CONFIG_HOME"), homeDir() + "/.config");
}

static std::string xdgCacheHome() {
    return satellite::xdgBaseDir(getenv("XDG_CACHE_HOME"), homeDir() + "/.cache");
}

static std::string appConfigDir() {
    const std::string dir = xdgConfigHome() + "/satellite";
    makeOwnerDirs(dir);
    return dir;
}

std::string updateDownloadDir() {
    const std::string dir = xdgCacheHome() + "/satellite/updates";
    makeOwnerDirs(dir);
    return dir;
}

std::string configPath() {
    std::string dir;
    if (configDirOverride(dir)) return dir + "/config.json";
    return appConfigDir() + "/config.json";
}

std::string getExeDir() {
    char buf[PATH_MAX];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    std::string path(buf);
    auto pos = path.find_last_of('/');
    return (pos != std::string::npos) ? path.substr(0, pos) : ".";
}
