// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/linux_apps_policy.h"

#include <algorithm>
#include <array>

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

bool argIndicatesBigPicture(std::string_view arg) noexcept {
    return arg == "-gamepadui" || arg == "-tenfoot" || arg == "steam://open/bigpicture";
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

bool isSteamBigPictureRunning(const std::vector<LinuxProcEntry>& processes) noexcept {
    for (const LinuxProcEntry& proc : processes) {
        if (proc.comm.starts_with("gamescope-sessi")) return true;
        if (!isSteamExecutableName(proc.comm)) {
            const bool arg0Gamescope =
                !proc.argv.empty() && proc.argv[0].find("gamescope-session") != std::string::npos;
            if (arg0Gamescope) return true;
            continue;
        }
        for (const std::string& arg : proc.argv) {
            if (argIndicatesBigPicture(arg)) return true;
        }
    }
    return false;
}

std::optional<int> findSteamProcessPid(const std::vector<LinuxProcEntry>& processes) noexcept {
    for (const LinuxProcEntry& proc : processes) {
        if (proc.pid > 0 && proc.comm == "steam") return proc.pid;
    }
    return std::nullopt;
}

} // namespace satellite::screen
