// SPDX-License-Identifier: LGPL-3.0-or-later
// The entry that starts Satellite at login (config.h). It is two files: a desktop's session reads
// the one, and a session without a desktop, such as SteamOS's Gaming Mode, has systemd start the
// other. What may be done to them is core/autostart_policy.h's to say.
#include "config.h"

#include "autostart_exec.h"
#include "config_posix.h"
#include "net/write_all.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <vector>

extern char** environ;

using satellite::EntryOwner;
using satellite::EntryStep;

namespace {

namespace fs = std::filesystem;

struct Entry {
    std::string folder;
    const char* name;
    std::string_view key; // of the line that starts the program
    std::string command;  // behind it, for this program
    std::string text;     // the whole file, for this program
    std::string (*programOf)(std::string_view command);
};

std::string ownProgram() {
    return satellite::linuxos::autostartProgram(getenv("APPIMAGE"), getExeDir() + "/satellite");
}

Entry desktopEntry() {
    Entry out{xdgConfigHome() + "/autostart",
              "satellite.desktop",
              "\nExec=",
              satellite::linuxos::desktopExec(ownProgram()),
              {},
              &satellite::linuxos::programOfDesktopExec};
    out.text = std::string("[Desktop Entry]\nType=Application\nName=") + APP_TITLE +
               "\nExec=" + out.command +
               "\nX-GNOME-Autostart-enabled=true\nNoDisplay=false\n"
               "Terminal=false\n";
    return out;
}

// SteamOS / Bazzite / ChimeraOS / CachyOS Gaming Mode (gamescope-session) persists Satellite
// across reboots and Desktop <-> Gaming Mode transitions by it, without relying on XDG autostart.
Entry unitEntry() {
    Entry out{xdgConfigHome() + "/systemd/user",
              "satellite.service",
              "\nExecStart=",
              satellite::linuxos::systemdExec(ownProgram()),
              {},
              &satellite::linuxos::programOfSystemdExec};
    out.text = "[Unit]\n"
               "Description=TinkerNorth Satellite Host Service\n"
               "After=pipewire.service pipewire-pulse.service wireplumber.service "
               "graphical-session.target\n"
               "Wants=pipewire.service\n\n"
               "[Service]\n"
               "Type=simple\n"
               "ExecStart=" +
               out.command +
               "\n"
               "Restart=on-failure\n"
               "RestartSec=2\n"
               "PassEnvironment=XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS WAYLAND_DISPLAY "
               "GAMESCOPE_WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE\n\n"
               "[Install]\n"
               "WantedBy=default.target\n";
    return out;
}

bool runSystemctlUser(const std::vector<const char*>& args) {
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
}

bool validateUserConfigDir(const std::string& rawDir, std::filesystem::path& outNorm) {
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

constexpr size_t MAX_ENTRY_BYTES = size_t{64} * size_t{1024};

// Empty where it cannot be read, is not a regular file, or is larger than an entry could be.
std::string readFixedFileInDir(const std::string& rawDir, const char* fileName) {
    std::filesystem::path normDir;
    if (!validateUserConfigDir(rawDir, normDir)) return {};
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return {};
    const int fd = ::openat(dirFd, fileName, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    ::close(dirFd);
    if (fd < 0) return {};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > MAX_ENTRY_BYTES) {
        ::close(fd);
        return {};
    }
    std::string out;
    out.reserve(static_cast<size_t>(st.st_size));
    std::array<char, 4096> chunk{};
    for (;;) {
        const ssize_t got = ::read(fd, chunk.data(), chunk.size());
        if (got < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return {};
        }
        if (got == 0) break;
        const auto count = static_cast<size_t>(got);
        if (count > MAX_ENTRY_BYTES - out.size()) {
            ::close(fd);
            return {};
        }
        out.append(chunk.data(), count);
    }
    ::close(fd);
    return out;
}

bool writeFixedFileInDir(const std::string& rawDir, const char* fileName,
                         std::string_view content) {
    std::filesystem::path normDir;
    if (!validateUserConfigDir(rawDir, normDir)) return false;
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return false;
    const int fd =
        ::openat(dirFd, fileName, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    ::close(dirFd);
    if (fd < 0) return false;
    const bool written = satellite::writeAll(fd, content);
    return ::close(fd) == 0 && written;
}

void unlinkFixedFileInDir(const std::string& rawDir, const char* fileName) {
    std::filesystem::path normDir;
    if (!validateUserConfigDir(rawDir, normDir)) return;
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return;
    (void)::unlinkat(dirFd, fileName, 0);
    ::close(dirFd);
}

EntryOwner ownerOf(const Entry& entry) {
    const fs::path path = fs::path(entry.folder) / entry.name;
    std::error_code error;
    if (fs::symlink_status(path, error).type() == fs::file_type::not_found) {
        return EntryOwner::Nobody;
    }
    const std::string text = "\n" + readFixedFileInDir(entry.folder, entry.name);
    const size_t line = text.find(entry.key);
    if (line == std::string::npos) return EntryOwner::Another;
    const size_t from = line + entry.key.size();
    const std::string command = text.substr(from, text.find('\n', from) - from);
    if (command == entry.command) return EntryOwner::Ours;
    const std::string program = entry.programOf(command);
    if (program == ownProgram()) return EntryOwner::OursOldForm;
    const bool isGone = program.starts_with('/') && !fs::exists(program, error) && !error;
    return isGone ? EntryOwner::Gone : EntryOwner::Another;
}

void take(EntryStep step, const Entry& entry) {
    switch (step) {
    case EntryStep::Leave:
        return;
    case EntryStep::Write:
        makeOwnerDirs(entry.folder);
        (void)writeFixedFileInDir(entry.folder, entry.name, entry.text);
        return;
    case EntryStep::Remove:
        unlinkFixedFileInDir(entry.folder, entry.name);
        return;
    }
}

} // namespace

// Either file starts Satellite.
EntryOwner autoStartOwner() {
    const EntryOwner owners[] = {ownerOf(desktopEntry()), ownerOf(unitEntry())};
    for (const EntryOwner first :
         {EntryOwner::Ours, EntryOwner::OursOldForm, EntryOwner::Gone, EntryOwner::Another}) {
        if (std::ranges::find(owners, first) != std::end(owners)) return first;
    }
    return EntryOwner::Nobody;
}

void setAutoStart(bool enable) {
    const Entry desktop = desktopEntry();
    const Entry unit = unitEntry();
    take(satellite::entryStepOnSwitch(enable, ownerOf(desktop)), desktop);
    const EntryStep step = satellite::entryStepOnSwitch(enable, ownerOf(unit));
    if (step == EntryStep::Leave) return;
    if (step == EntryStep::Remove) (void)runSystemctlUser({"disable", unit.name});
    take(step, unit);
    (void)runSystemctlUser({"daemon-reload"});
    if (step == EntryStep::Write) (void)runSystemctlUser({"enable", unit.name});
}

void repairAutoStart(bool isWanted) {
    const Entry desktop = desktopEntry();
    const Entry unit = unitEntry();
    take(satellite::entryStepAtStart(isWanted, ownerOf(desktop)), desktop);
    const EntryStep step = satellite::entryStepAtStart(isWanted, ownerOf(unit));
    take(step, unit);
    if (step == EntryStep::Write) (void)runSystemctlUser({"daemon-reload"});
}
