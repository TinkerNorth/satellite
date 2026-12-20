// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "config_posix.h"
#include "core/xdg_base_dir.h"
#include "desktop_exec.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <climits>
#include <cstdlib>

static std::string xdgConfigHome() {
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

static std::string autostartDir() {
    const std::string dir = xdgConfigHome() + "/autostart";
    makeOwnerDirs(dir);
    return dir;
}

static std::string autostartPath() { return autostartDir() + "/satellite.desktop"; }

void setAutoStart(bool enable) {
    std::string path = autostartPath();
    if (enable) {
        const std::string execValue = satellite::linuxos::resolveAutostartExec(
            getenv("APPIMAGE"), getExeDir() + "/satellite");
        std::ofstream f(path);
        if (!f.is_open()) return;
        f << "[Desktop Entry]\n"
          << "Type=Application\n"
          << "Name=" << APP_TITLE << "\n"
          << "Exec=" << execValue << "\n"
          << "X-GNOME-Autostart-enabled=true\n"
          << "NoDisplay=false\n"
          << "Terminal=false\n";
    } else {
        unlink(path.c_str());
    }
}

bool getAutoStart() {
    struct stat st;
    return stat(autostartPath().c_str(), &st) == 0;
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
