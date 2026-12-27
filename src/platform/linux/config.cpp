// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "config_posix.h"
#include "core/xdg_base_dir.h"
#include "desktop_exec.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <string_view>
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

static std::string systemdUserDir() {
    const std::string dir = xdgConfigHome() + "/systemd/user";
    makeOwnerDirs(dir);
    return dir;
}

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

static bool validateUserConfigDir(const std::string& rawDir, std::filesystem::path& outNorm) {
    if (rawDir.empty() || rawDir[0] != '/' || rawDir.find('\0') != std::string::npos) {
        return false;
    }
    const std::filesystem::path norm = std::filesystem::path(rawDir).lexically_normal();
    if (!norm.is_absolute()) return false;
    for (const auto& part : norm) {
        if (part == "..") return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(norm, ec)) return false;
    outNorm = norm;
    return true;
}

static bool writeFixedFileInDir(const std::string& rawDir, const char* fileName,
                                std::string_view content) {
    std::filesystem::path normDir;
    if (!validateUserConfigDir(rawDir, normDir)) return false;
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return false;
    const int fd =
        ::openat(dirFd, fileName, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    ::close(dirFd);
    if (fd < 0) return false;
    size_t written = 0U;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return ::close(fd) == 0;
}

static void unlinkFixedFileInDir(const std::string& rawDir, const char* fileName) {
    std::filesystem::path normDir;
    if (!validateUserConfigDir(rawDir, normDir)) return;
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return;
    (void)::unlinkat(dirFd, fileName, 0);
    ::close(dirFd);
}

static bool fixedFileExistsInDir(const std::string& rawDir, const char* fileName) {
    std::filesystem::path normDir;
    if (!validateUserConfigDir(rawDir, normDir)) return false;
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return false;
    struct stat st{};
    const bool exists = ::fstatat(dirFd, fileName, &st, AT_SYMLINK_NOFOLLOW) == 0;
    ::close(dirFd);
    return exists;
}

void setAutoStart(bool enable) {
    const std::string desktopDir = autostartDir();
    const std::string unitDir = systemdUserDir();
    if (enable) {
        const std::string execValue = satellite::linuxos::resolveAutostartExec(
            getenv("APPIMAGE"), getExeDir() + "/satellite");
        // Write XDG desktop autostart for KDE/GNOME/wlroots desktop sessions.
        const std::string desktopBody = std::string("[Desktop Entry]\nType=Application\nName=") +
                                        APP_TITLE + "\nExec=" + execValue +
                                        "\nX-GNOME-Autostart-enabled=true\nNoDisplay=false\n"
                                        "Terminal=false\n";
        (void)writeFixedFileInDir(desktopDir, "satellite.desktop", desktopBody);

        // Write systemd --user service unit so SteamOS / Bazzite / ChimeraOS / CachyOS
        // Gaming Mode (gamescope-session) persists Satellite across reboots and
        // Desktop <-> Gaming Mode transitions without relying on XDG autostart.
        const std::string unitBody =
            "[Unit]\n"
            "Description=TinkerNorth Satellite Host Service\n"
            "After=pipewire.service pipewire-pulse.service wireplumber.service "
            "graphical-session.target\n"
            "Wants=pipewire.service\n\n"
            "[Service]\n"
            "Type=simple\n"
            "ExecStart=" +
            execValue +
            "\n"
            "Restart=on-failure\n"
            "RestartSec=2\n"
            "PassEnvironment=XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS WAYLAND_DISPLAY "
            "GAMESCOPE_WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE\n\n"
            "[Install]\n"
            "WantedBy=default.target\n";
        (void)writeFixedFileInDir(unitDir, "satellite.service", unitBody);
        (void)runSystemctlUser({"daemon-reload"});
        (void)runSystemctlUser({"enable", "satellite.service"});
    } else {
        (void)runSystemctlUser({"disable", "satellite.service"});
        unlinkFixedFileInDir(desktopDir, "satellite.desktop");
        unlinkFixedFileInDir(unitDir, "satellite.service");
        (void)runSystemctlUser({"daemon-reload"});
    }
}

bool getAutoStart() {
    return fixedFileExistsInDir(autostartDir(), "satellite.desktop") ||
           fixedFileExistsInDir(systemdUserDir(), "satellite.service");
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
