// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/linux_apps_policy.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace satellite::screen {

namespace {

constexpr std::string_view FLATPAK_STEAM_ID = "com.valvesoftware.Steam";
constexpr std::string_view APPIMAGE_MOUNT_PREFIX = "/tmp/.mount_";

bool isAppImageOnlyKey(std::string_view key) noexcept {
    constexpr std::array<std::string_view, 6> KEYS = {
        "APPDIR", "APPIMAGE", "ARGV0", "OWD", "APPIMAGE_EXTRACT_AND_RUN", "PERLLIB",
    };
    return std::find(KEYS.begin(), KEYS.end(), key) != KEYS.end();
}

bool isColonPathKey(std::string_view key) noexcept {
    constexpr std::array<std::string_view, 7> KEYS = {
        "LD_LIBRARY_PATH", "LD_PRELOAD", "QT_PLUGIN_PATH", "GSETTINGS_SCHEMA_DIR",
        "GI_TYPELIB_PATH", "GTK_PATH",   "XDG_DATA_DIRS",
    };
    return std::find(KEYS.begin(), KEYS.end(), key) != KEYS.end();
}

bool pathInsideAppImage(std::string_view entry, std::string_view appDir) noexcept {
    if (entry.empty()) return false;
    if (!appDir.empty() && entry.starts_with(appDir)) return true;
    return entry.starts_with(APPIMAGE_MOUNT_PREFIX);
}

std::string filterColonPaths(std::string_view value, std::string_view appDir) {
    std::string out;
    size_t pos = 0;
    while (pos <= value.size()) {
        const size_t colon = value.find(':', pos);
        const std::string_view part =
            colon == std::string_view::npos ? value.substr(pos) : value.substr(pos, colon - pos);
        if (!part.empty() && !pathInsideAppImage(part, appDir)) {
            if (!out.empty()) out.push_back(':');
            out.append(part);
        }
        if (colon == std::string_view::npos) break;
        pos = colon + 1;
    }
    return out;
}

LinuxSteamPlan makeDirectBinaryPlan(LinuxSteamInstallKind kind, const std::string& binary) {
    LinuxSteamPlan plan;
    plan.kind = kind;
    plan.launchBigPicture = {binary, {binary, "-gamepadui"}};
    plan.bringForwardBigPicture = {binary, {binary, "steam://open/bigpicture"}};
    plan.closeBigPicture = {binary, {binary, "steam://close/bigpicture"}};
    return plan;
}

bool isSteamExecutableName(std::string_view comm) noexcept {
    return comm == "steam" || comm == "steamwebhelper" || comm == "steam.sh";
}

bool isSteamCloseCandidateComm(std::string_view comm) noexcept {
    return isSteamExecutableName(comm) || comm == "reaper";
}

bool argIndicatesBigPicture(std::string_view arg) noexcept {
    return arg == "-gamepadui" || arg == "-tenfoot" || arg == "steam://open/bigpicture";
}

constexpr char asciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool eqCi(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLower(a[i]) != asciiLower(b[i])) return false;
    }
    return true;
}

bool containsCi(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (eqCi(std::string_view(haystack.data() + i, needle.size()), needle)) return true;
    }
    return false;
}

// Extracts the `index`-th whitespace-separated token after `')'` in /proc/<pid>/stat
// (0 = state, 1 = ppid, 19 = starttime).
std::optional<std::string_view> procStatFieldAfterComm(std::string_view statLine,
                                                       size_t indexAfterParen) noexcept {
    const size_t closeParen = statLine.rfind(')');
    if (closeParen == std::string_view::npos) return std::nullopt;
    size_t pos = closeParen + 1U;
    size_t field = 0;
    while (pos < statLine.size()) {
        while (pos < statLine.size() && (statLine[pos] == ' ' || statLine[pos] == '\t')) ++pos;
        if (pos >= statLine.size()) break;
        const size_t start = pos;
        while (pos < statLine.size() && statLine[pos] != ' ' && statLine[pos] != '\t' &&
               statLine[pos] != '\r' && statLine[pos] != '\n') {
            ++pos;
        }
        if (field == indexAfterParen) {
            return std::string_view(statLine.data() + start, pos - start);
        }
        ++field;
    }
    return std::nullopt;
}

bool isSteamHelperBigPictureRunning(const std::vector<LinuxProcEntry>& processes) noexcept {
    for (const LinuxProcEntry& proc : processes) {
        if (proc.comm != "steamwebhelper") continue;
        for (const std::string& arg : proc.argv) {
            if (argIndicatesBigPicture(arg)) return true;
        }
    }
    return false;
}

} // namespace

const char* linuxSteamInstallKindName(LinuxSteamInstallKind kind) noexcept {
    switch (kind) {
    case LinuxSteamInstallKind::None:
        return "none";
    case LinuxSteamInstallKind::SteamOsGamescope:
        return "steamos";
    case LinuxSteamInstallKind::Native:
        return "native";
    case LinuxSteamInstallKind::Flatpak:
        return "flatpak";
    case LinuxSteamInstallKind::Snap:
        return "snap";
    }
    return "none";
}

LinuxSteamPlan planLinuxSteam(const LinuxSteamProbe& probe) {
    if ((probe.isSteamOs || probe.hasGamescopeDisplay) && !probe.nativeSteamBinary.empty()) {
        return makeDirectBinaryPlan(LinuxSteamInstallKind::SteamOsGamescope,
                                    probe.nativeSteamBinary);
    }
    if (!probe.nativeSteamBinary.empty()) {
        return makeDirectBinaryPlan(LinuxSteamInstallKind::Native, probe.nativeSteamBinary);
    }
    if (probe.hasFlatpakBinary && probe.hasFlatpakSteam) {
        LinuxSteamPlan plan;
        plan.kind = LinuxSteamInstallKind::Flatpak;
        const std::string appId(FLATPAK_STEAM_ID);
        plan.launchBigPicture = {"flatpak", {"flatpak", "run", appId, "-gamepadui"}};
        plan.bringForwardBigPicture = {"flatpak",
                                       {"flatpak", "run", appId, "steam://open/bigpicture"}};
        plan.closeBigPicture = {"flatpak", {"flatpak", "run", appId, "steam://close/bigpicture"}};
        plan.forceKillCommand = {"flatpak", {"flatpak", "kill", appId}};
        return plan;
    }
    if (!probe.snapSteamBinary.empty()) {
        return makeDirectBinaryPlan(LinuxSteamInstallKind::Snap, probe.snapSteamBinary);
    }
    return {};
}

std::vector<std::pair<std::string, std::string>>
scrubAppImageEnvironment(const std::vector<std::pair<std::string, std::string>>& env) {
    std::string appDir;
    bool inAppImage = false;
    for (const auto& [k, v] : env) {
        if (k == "APPDIR" && !v.empty()) {
            appDir = v;
            inAppImage = true;
        } else if (k == "APPIMAGE" && !v.empty()) {
            inAppImage = true;
        }
    }
    if (!inAppImage) return env;

    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(env.size());
    for (const auto& [k, v] : env) {
        if (isAppImageOnlyKey(k)) continue;
        if (isColonPathKey(k)) {
            const std::string filtered = filterColonPaths(v, appDir);
            if (!filtered.empty()) out.emplace_back(k, filtered);
            continue;
        }
        if (!appDir.empty() && v.starts_with(appDir)) continue;
        out.emplace_back(k, v);
    }
    return out;
}

std::vector<std::string> parseProcCmdline(std::string_view raw) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < raw.size()) {
        const size_t nul = raw.find('\0', start);
        const size_t end = nul == std::string_view::npos ? raw.size() : nul;
        if (end > start) out.emplace_back(raw.substr(start, end - start));
        if (nul == std::string_view::npos) break;
        start = nul + 1;
    }
    return out;
}

std::optional<uint64_t> parseProcStatStartTime(std::string_view statLine) noexcept {
    // Field 22 (1-indexed) is index 19 after the closing ')' of comm (field 2).
    const std::optional<std::string_view> token = procStatFieldAfterComm(statLine, 19U);
    if (!token || token->empty()) return std::nullopt;
    uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(token->data(), token->data() + token->size(), value);
    if (ec != std::errc{} || ptr != token->data() + token->size()) return std::nullopt;
    return value;
}

std::optional<int> parseProcStatPpid(std::string_view statLine) noexcept {
    // Field 4 (1-indexed) is index 1 after the closing ')' of comm (field 2).
    const std::optional<std::string_view> token = procStatFieldAfterComm(statLine, 1U);
    if (!token || token->empty()) return std::nullopt;
    int value = 0;
    const auto [ptr, ec] = std::from_chars(token->data(), token->data() + token->size(), value);
    if (ec != std::errc{} || ptr != token->data() + token->size() || value < 0) {
        return std::nullopt;
    }
    return value;
}

bool isGamescopeSessionActive(const std::vector<LinuxProcEntry>& processes) noexcept {
    for (const LinuxProcEntry& proc : processes) {
        if (proc.comm.starts_with("gamescope-sessi")) return true;
        if (!proc.argv.empty() && proc.argv[0].find("gamescope-session") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool isLinuxSteamBigPictureWindow(const LinuxWindowInfo& win,
                                  const std::vector<LinuxProcEntry>& processes) noexcept {
    if (!win.mapped) return false;
    const bool steamClass = eqCi(win.wmClass, "steamwebhelper") || eqCi(win.wmClass, "sdl_app") ||
                            eqCi(win.wmClass, "steam");
    bool steamPid = false;
    if (win.pid > 0) {
        for (const LinuxProcEntry& proc : processes) {
            if (proc.pid == win.pid && isSteamExecutableName(proc.comm)) {
                steamPid = true;
                break;
            }
        }
    }
    if (!steamClass && !steamPid) return false;
    if (eqCi(win.title, "Steam Big Picture Mode") || containsCi(win.title, "Big Picture")) {
        return true;
    }
    return eqCi(win.wmClass, "sdl_app") && steamPid;
}

bool evaluateLinuxSteamRunning(const LinuxSteamRuntimeSnapshot& snapshot) noexcept {
    if (isGamescopeSessionActive(snapshot.processes)) return true;
    if (snapshot.windowProbeAvailable) {
        return std::any_of(snapshot.windows.begin(), snapshot.windows.end(),
                           [&](const LinuxWindowInfo& win) {
                               return isLinuxSteamBigPictureWindow(win, snapshot.processes);
                           });
    }
    if (snapshot.bigPictureClosedSignal) {
        return isSteamHelperBigPictureRunning(snapshot.processes);
    }
    return isSteamBigPictureRunning(snapshot.processes);
}

bool isSteamBigPictureRunning(const std::vector<LinuxProcEntry>& processes) noexcept {
    if (isGamescopeSessionActive(processes)) return true;
    for (const LinuxProcEntry& proc : processes) {
        if (!isSteamExecutableName(proc.comm)) continue;
        for (const std::string& arg : proc.argv) {
            if (argIndicatesBigPicture(arg)) return true;
        }
    }
    return false;
}

std::vector<LinuxProcessTarget> findSteamCloseTargets(const std::vector<LinuxProcEntry>& processes,
                                                      int selfPid, bool gamescopeActive) {
    std::vector<LinuxProcessTarget> out;
    for (const LinuxProcEntry& proc : processes) {
        if (!isProcessKillSafe(proc.pid, selfPid, proc.comm)) continue;
        if (!proc.argv.empty() && isProcessNameDenylisted(proc.argv[0])) continue;
        if (gamescopeActive) {
            if (proc.comm == "reaper") {
                out.push_back({proc.pid, proc.startTimeTicks, proc.comm});
            }
            continue;
        }
        if (isSteamCloseCandidateComm(proc.comm)) {
            out.push_back({proc.pid, proc.startTimeTicks, proc.comm});
        }
    }
    return out;
}

std::optional<int> findSteamProcessPid(const std::vector<LinuxProcEntry>& processes) noexcept {
    for (const LinuxProcEntry& proc : processes) {
        if (proc.pid > 0 && proc.comm == "steam") return proc.pid;
    }
    return std::nullopt;
}

} // namespace satellite::screen
