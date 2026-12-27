// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "config_posix.h"
#include "core/xdg_base_dir.h"
#include "desktop_exec.h"

#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <climits>
#include <cstdlib>
#include <vector>

extern char** environ;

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

static std::string systemdUserDir() {
    const std::string dir = xdgConfigHome() + "/systemd/user";
    makeOwnerDirs(dir);
    return dir;
}

static std::string systemdUserUnitPath() { return systemdUserDir() + "/satellite.service"; }

static bool runSystemctlUser(const std::vector<const char*>& args) {
#ifdef SATELLITE_BUILD_TESTS
    (void)args;
    return false;
#else
    if (::access("/usr/bin/systemctl", X_OK) != 0 && ::access("/bin/systemctl", X_OK) != 0) {
        return false;
    }
    const char* bin =
        ::access("/usr/bin/systemctl", X_OK) == 0 ? "/usr/bin/systemctl" : "/bin/systemctl";
    std::vector<char*> argv;
    argv.reserve(args.size() + 3U);
    argv.push_back(const_cast<char*>(bin));
    argv.push_back(const_cast<char*>("--user"));
    for (const char* a : args) argv.push_back(const_cast<char*>(a));
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (::posix_spawn(&pid, bin, nullptr, nullptr, argv.data(), environ) != 0) return false;
    int status = 0;
    return ::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

void setAutoStart(bool enable) {
    const std::string desktopPath = autostartPath();
    const std::string unitPath = systemdUserUnitPath();
    if (enable) {
        const std::string execValue = satellite::linuxos::resolveAutostartExec(
            getenv("APPIMAGE"), getExeDir() + "/satellite");
        // Write XDG desktop autostart for KDE/GNOME/wlroots desktop sessions.
        if (std::ofstream f(desktopPath); f.is_open()) {
            f << "[Desktop Entry]\n"
              << "Type=Application\n"
              << "Name=" << APP_TITLE << "\n"
              << "Exec=" << execValue << "\n"
              << "X-GNOME-Autostart-enabled=true\n"
              << "NoDisplay=false\n"
              << "Terminal=false\n";
        }
        // Write systemd --user service unit so SteamOS / Bazzite / ChimeraOS / CachyOS
        // Gaming Mode (gamescope-session) persists Satellite across reboots and
        // Desktop <-> Gaming Mode transitions without relying on XDG autostart.
        if (std::ofstream u(unitPath); u.is_open()) {
            u << "[Unit]\n"
              << "Description=TinkerNorth Satellite Host Service\n"
              << "After=pipewire.service pipewire-pulse.service wireplumber.service "
                 "graphical-session.target\n"
              << "Wants=pipewire.service\n\n"
              << "[Service]\n"
              << "Type=simple\n"
              << "ExecStart=" << execValue << "\n"
              << "Restart=on-failure\n"
              << "RestartSec=2\n"
              << "PassEnvironment=XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS WAYLAND_DISPLAY "
                 "GAMESCOPE_WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE\n\n"
              << "[Install]\n"
              << "WantedBy=default.target\n";
        }
        (void)runSystemctlUser({"daemon-reload"});
        (void)runSystemctlUser({"enable", "satellite.service"});
    } else {
        (void)runSystemctlUser({"disable", "satellite.service"});
        unlink(desktopPath.c_str());
        unlink(unitPath.c_str());
        (void)runSystemctlUser({"daemon-reload"});
    }
}

bool getAutoStart() {
    struct stat st{};
    return stat(autostartPath().c_str(), &st) == 0 || stat(systemdUserUnitPath().c_str(), &st) == 0;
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
