// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_apps.h"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

extern char** environ;

namespace satellite::screen::linuxos {

namespace {

constexpr const char* STEAM_APP_ID = "steamBigPicture";

bool isExecutableFile(const std::string& path) {
    return !path.empty() && ::access(path.c_str(), X_OK) == 0;
}

bool dirExists(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::is_directory(p, ec);
}

std::string envVal(const char* name) {
    const char* const raw = std::getenv(name);
    return raw != nullptr ? std::string(raw) : std::string();
}

bool detectSteamOs() {
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line)) {
        if (line == "ID=steamos" || line == "ID=\"steamos\"") return true;
    }
    return false;
}

std::string findInPath(const char* binary) {
    const std::string pathEnv = envVal("PATH");
    size_t pos = 0;
    while (pos <= pathEnv.size()) {
        const size_t colon = pathEnv.find(':', pos);
        const std::string dir =
            colon == std::string::npos ? pathEnv.substr(pos) : pathEnv.substr(pos, colon - pos);
        if (!dir.empty()) {
            const std::string candidate = dir + "/" + binary;
            if (isExecutableFile(candidate)) return candidate;
        }
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return {};
}

std::vector<std::pair<std::string, std::string>> readCurrentEnv() {
    std::vector<std::pair<std::string, std::string>> out;
    if (environ == nullptr) return out;
    for (char** p = environ; *p != nullptr; ++p) {
        const std::string_view entry(*p);
        const size_t eq = entry.find('=');
        if (eq == std::string_view::npos) continue;
        out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
    }
    return out;
}

bool isZombieOrDeadProcStat(const std::filesystem::path& procDir) {
    std::ifstream statFile(procDir / "stat");
    std::string line;
    if (!std::getline(statFile, line)) return false;
    const size_t closeParen = line.rfind(')');
    if (closeParen == std::string::npos || closeParen + 2U >= line.size()) return false;
    const char state = line[closeParen + 2U];
    return state == 'Z' || state == 'X' || state == 'x';
}

} // namespace

LinuxAppsPort::LinuxAppsPort() {
    watcher_ = std::thread([this] { watchLoop(); });
}

LinuxAppsPort::~LinuxAppsPort() {
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    if (watcher_.joinable()) watcher_.join();
    reapSpawned();
}

void LinuxAppsPort::setChangeCallback(std::function<void()> changed) {
    const std::lock_guard<std::mutex> lock(cbMtx_);
    changed_ = std::move(changed);
}

LinuxSteamPlan LinuxAppsPort::discoverSteam() const {
    LinuxSteamProbe probe;
    probe.isSteamOs = detectSteamOs();
    probe.hasGamescopeDisplay = !envVal("GAMESCOPE_WAYLAND_DISPLAY").empty();

    const std::string home = envVal("HOME");
    const std::array<std::string, 4> nativeCandidates = {
        "/usr/bin/steam",
        "/usr/games/steam",
        "/usr/local/bin/steam",
        home.empty() ? std::string() : home + "/.local/share/Steam/steam.sh",
    };
    for (const std::string& cand : nativeCandidates) {
        if (isExecutableFile(cand)) {
            probe.nativeSteamBinary = cand;
            break;
        }
    }

    probe.hasFlatpakBinary = !findInPath("flatpak").empty();
    const bool sysFlatpak = dirExists("/var/lib/flatpak/app/com.valvesoftware.Steam");
    const bool usrFlatpak =
        !home.empty() && dirExists(home + "/.local/share/flatpak/app/com.valvesoftware.Steam");
    probe.hasFlatpakSteam = sysFlatpak || usrFlatpak;

    if (isExecutableFile("/snap/bin/steam")) probe.snapSteamBinary = "/snap/bin/steam";
    return planLinuxSteam(probe);
}

std::vector<LinuxProcEntry> LinuxAppsPort::scanProc() const {
    std::vector<LinuxProcEntry> out;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.empty() || !std::all_of(name.begin(), name.end(),
                                         [](unsigned char c) { return std::isdigit(c) != 0; })) {
            continue;
        }
        int pid = 0;
        const auto [ptr, numEc] = std::from_chars(name.data(), name.data() + name.size(), pid);
        if (numEc != std::errc{} || ptr != name.data() + name.size() || pid <= 0) continue;
        if (isZombieOrDeadProcStat(entry.path())) continue;

        std::ifstream commFile(entry.path() / "comm");
        std::string comm;
        if (!std::getline(commFile, comm)) continue;

        std::ifstream cmdFile(entry.path() / "cmdline", std::ios::binary);
        std::ostringstream ss;
        ss << cmdFile.rdbuf();
        LinuxProcEntry proc;
        proc.pid = pid;
        proc.comm = std::move(comm);
        proc.argv = parseProcCmdline(ss.str());
        out.push_back(std::move(proc));
    }
    return out;
}

std::optional<int64_t> LinuxAppsPort::spawnCommand(const LinuxCommand& cmd) const {
    if (cmd.program.empty() || cmd.args.empty()) return ENOENT;
    std::string execPath = cmd.program;
    if (execPath.find('/') == std::string::npos) {
        execPath = findInPath(cmd.program.c_str());
        if (execPath.empty()) return ENOENT;
    }

    const auto cleanedEnv = scrubAppImageEnvironment(readCurrentEnv());
    std::vector<std::string> envStrings;
    envStrings.reserve(cleanedEnv.size());
    for (const auto& [k, v] : cleanedEnv) {
        std::string entry;
        entry.reserve(k.size() + 1U + v.size());
        entry.append(k);
        entry.push_back('=');
        entry.append(v);
        envStrings.push_back(std::move(entry));
    }
    std::vector<char*> envp;
    envp.reserve(envStrings.size() + 1);
    for (std::string& s : envStrings) envp.push_back(s.data());
    envp.push_back(nullptr);

    std::vector<std::string> argCopy = cmd.args;
    std::vector<char*> argv;
    argv.reserve(argCopy.size() + 1);
    for (std::string& a : argCopy) argv.push_back(a.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = 0;
    const int rc =
        ::posix_spawn(&pid, execPath.c_str(), &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return static_cast<int64_t>(rc);
    if (pid > 0) {
        const std::lock_guard<std::mutex> lock(spawnedMtx_);
        spawnedPids_.push_back(pid);
    }
    reapSpawned();
    return std::nullopt;
}

bool LinuxAppsPort::reapSpawned() const {
    const std::lock_guard<std::mutex> lock(spawnedMtx_);
    auto it = spawnedPids_.begin();
    while (it != spawnedPids_.end()) {
        int status = 0;
        const pid_t r = ::waitpid(*it, &status, WNOHANG);
        if (r > 0 || (r < 0 && errno == ECHILD)) {
            it = spawnedPids_.erase(it);
        } else {
            ++it;
        }
    }
    return !spawnedPids_.empty();
}

std::vector<FoundApp> LinuxAppsPort::list() {
    reapSpawned();
    std::vector<FoundApp> apps;
    const LinuxSteamPlan plan = discoverSteam();
    if (plan.kind == LinuxSteamInstallKind::None) return apps;

    const bool running = isSteamBigPictureRunning(scanProc());
    lastRunning_.store(running, std::memory_order_relaxed);
    if (running) {
        watchActive_.store(true, std::memory_order_release);
        wake_.notify();
    }
    apps.push_back({STEAM_APP_ID, STEAM_APP_ID, "Steam Big Picture", running});
    return apps;
}

std::optional<int64_t> LinuxAppsPort::start(const std::string& id) {
    if (id != STEAM_APP_ID) return EINVAL;
    const LinuxSteamPlan plan = discoverSteam();
    if (plan.kind == LinuxSteamInstallKind::None) return ENOENT;
    const std::optional<int64_t> err = spawnCommand(plan.launchBigPicture);
    if (!err) {
        watchActive_.store(true, std::memory_order_release);
        wake_.notify();
    }
    return err;
}

void LinuxAppsPort::bringForward(const std::string& id) {
    if (id != STEAM_APP_ID) return;
    const LinuxSteamPlan plan = discoverSteam();
    if (plan.kind == LinuxSteamInstallKind::None) return;
    const std::optional<int64_t> err = spawnCommand(plan.bringForwardBigPicture);
    if (!err) wake_.notify();
}

void LinuxAppsPort::askToClose(const std::string& id) {
    if (id != STEAM_APP_ID) return;
    const LinuxSteamPlan plan = discoverSteam();
    if (plan.kind != LinuxSteamInstallKind::None) {
        const std::optional<int64_t> err = spawnCommand(plan.closeBigPicture);
        if (!err) {
            watchActive_.store(true, std::memory_order_release);
            wake_.notify();
            return;
        }
    }
    // Gentle SIGTERM fallback only when steam://close/bigpicture could not spawn;
    // never SIGKILL.
    const std::optional<int> pid = findSteamProcessPid(scanProc());
    if (pid) {
        ::kill(static_cast<pid_t>(*pid), SIGTERM);
        watchActive_.store(true, std::memory_order_release);
        wake_.notify();
    }
}

void LinuxAppsPort::watchLoop() {
    using Clock = std::chrono::steady_clock;
    constexpr auto POLL_INTERVAL = std::chrono::seconds(1);
    constexpr int IDLE_POLLS_AFTER_STOP = 12;
    int quietPolls = 0;

    while (!stopping_.load(std::memory_order_acquire)) {
        const bool hasPendingChildren = reapSpawned();
        if (!watchActive_.load(std::memory_order_acquire)) {
            if (hasPendingChildren) {
                wake_.wait(Clock::now() + POLL_INTERVAL);
                continue;
            }
            wake_.wait(std::nullopt);
            quietPolls = 0;
            continue;
        }
        const bool running = isSteamBigPictureRunning(scanProc());
        const bool prev = lastRunning_.exchange(running, std::memory_order_relaxed);
        if (running != prev) {
            std::function<void()> cb;
            {
                const std::lock_guard<std::mutex> lock(cbMtx_);
                cb = changed_;
            }
            if (cb) cb();
        }
        if (running) {
            quietPolls = 0;
        } else if (++quietPolls >= IDLE_POLLS_AFTER_STOP) {
            watchActive_.store(false, std::memory_order_release);
            continue;
        }
        wake_.wait(Clock::now() + POLL_INTERVAL);
    }
}

} // namespace satellite::screen::linuxos
