// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/app_close_policy.h"

#include <algorithm>

namespace satellite::screen {

namespace {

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

bool startsWithCi(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (asciiLower(text[i]) != asciiLower(prefix[i])) return false;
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

std::string_view trimEdges(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n' || text.front() == '\0')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n' || text.back() == '\0')) {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view baseFileName(std::string_view path) noexcept {
    path = trimEdges(path);
    while (!path.empty() && (path.back() == '/' || path.back() == '\\')) { path.remove_suffix(1); }
    const size_t slash = path.find_last_of("/\\");
    if (slash != std::string_view::npos) path.remove_prefix(slash + 1U);
    return path;
}

bool matchesDenylistToken(std::string_view token) noexcept {
    if (token.empty()) return false;
    for (const std::string_view denied : OS_SHELL_DENYLIST) {
        if (eqCi(token, denied)) return true;
    }
    // Linux /proc/<pid>/comm truncates process names to 15 bytes.
    if (startsWithCi(token, "gamescope-sessi")) return true;
    // Also refuse macOS .app suffix forms such as "Finder.app" or "Dock.app".
    constexpr std::string_view APP_SUFFIX = ".app";
    if (token.size() > APP_SUFFIX.size() &&
        eqCi(std::string_view(token.data() + (token.size() - APP_SUFFIX.size()), APP_SUFFIX.size()),
             APP_SUFFIX)) {
        const std::string_view stem(token.data(), token.size() - APP_SUFFIX.size());
        for (const std::string_view denied : OS_SHELL_DENYLIST) {
            if (eqCi(stem, denied)) return true;
        }
    }
    return false;
}

bool isMacSteamOwnerName(std::string_view ownerName) noexcept {
    const std::string_view trimmed = trimEdges(ownerName);
    return eqCi(trimmed, "steam") || eqCi(trimmed, "steam_osx") ||
           eqCi(trimmed, "steamwebhelper") || startsWithCi(trimmed, "steam helper");
}

} // namespace

bool isAppIdDenylisted(std::string_view appId) noexcept {
    const std::string_view trimmed = trimEdges(appId);
    if (trimmed.empty()) return true;
    if (matchesDenylistToken(trimmed)) return true;
    // Also check dev-app slugs such as "dev:com.apple.finder".
    constexpr std::string_view DEV_PREFIX = "dev:";
    if (startsWithCi(trimmed, DEV_PREFIX)) {
        return matchesDenylistToken(std::string_view(trimmed.data() + DEV_PREFIX.size(),
                                                     trimmed.size() - DEV_PREFIX.size()));
    }
    return false;
}

bool isProcessNameDenylisted(std::string_view nameOrPath) noexcept {
    const std::string_view name = baseFileName(nameOrPath);
    if (name.empty()) return false;
    return matchesDenylistToken(name);
}

bool isBundleIdDenylisted(std::string_view bundleId) noexcept {
    const std::string_view trimmed = trimEdges(bundleId);
    if (trimmed.empty()) return false;
    return matchesDenylistToken(trimmed);
}

bool isProcessKillSafe(int64_t pid, int64_t selfPid, std::string_view processNameOrPath,
                       std::string_view bundleId) noexcept {
    if (pid <= 1) return false;
    if (selfPid > 0 && pid == selfPid) return false;
    const std::string_view name = baseFileName(processNameOrPath);
    const std::string_view bundle = trimEdges(bundleId);
    if (name.empty() && bundle.empty()) return false;
    if (!name.empty() && isProcessNameDenylisted(name)) return false;
    if (!bundle.empty() && isBundleIdDenylisted(bundle)) return false;
    return true;
}

bool isSteamCoreProcess(std::string_view nameOrPath) noexcept {
    const std::string_view name = baseFileName(nameOrPath);
    if (name.empty()) return false;
    return eqCi(name, "steam") || eqCi(name, "steam.exe") || eqCi(name, "steam.sh") ||
           eqCi(name, "steam_osx") || eqCi(name, "steamwebhelper") ||
           eqCi(name, "steamwebhelper.exe") || eqCi(name, "steamservice") ||
           eqCi(name, "steamservice.exe") || startsWithCi(name, "steam helper");
}

bool isGameProcessKillSafe(int64_t pid, int64_t selfPid, std::string_view processNameOrPath,
                           std::string_view bundleId) noexcept {
    if (!isProcessKillSafe(pid, selfPid, processNameOrPath, bundleId)) return false;
    if (isSteamCoreProcess(processNameOrPath)) return false;
    if (eqCi(trimEdges(bundleId), "com.valvesoftware.steam")) return false;
    return true;
}

bool parseForceQueryParam(std::string_view value) noexcept {
    const std::string_view trimmed = trimEdges(value);
    return trimmed == "1" || eqCi(trimmed, "true");
}

bool isMacSteamBigPictureWindow(const MacWindowInfo& win,
                                const std::vector<int32_t>& steamPids) noexcept {
    if (!win.onScreen || win.layer != 0) return false;
    const bool pidMatches = win.ownerPid > 0 && std::find(steamPids.begin(), steamPids.end(),
                                                          win.ownerPid) != steamPids.end();
    const bool ownerMatches = pidMatches || isMacSteamOwnerName(win.ownerName);
    if (!ownerMatches) return false;

    const std::string_view title = trimEdges(win.title);
    if (!title.empty()) {
        return eqCi(title, "Steam Big Picture Mode") || containsCi(title, "Big Picture");
    }

    // When Screen Recording permission has not yet exposed kCGWindowName, fall
    // back to checking whether a Steam window covers a full display.
    constexpr double DISPLAY_TOLERANCE_PX = 4.0;
    if (win.displayWidth > 0.0 && win.displayHeight > 0.0) {
        const bool coversWidth = win.width >= win.displayWidth - DISPLAY_TOLERANCE_PX;
        const bool coversHeight = win.height >= win.displayHeight - DISPLAY_TOLERANCE_PX;
        return coversWidth && coversHeight;
    }
    return false;
}

bool isMacSteamBigPictureRunning(bool steamProcessRunning, bool windowListAvailable,
                                 const std::vector<MacWindowInfo>& windows,
                                 const std::vector<int32_t>& steamPids) noexcept {
    if (!steamProcessRunning) return false;
    if (!windowListAvailable) return true;
    return std::any_of(windows.begin(), windows.end(), [&](const MacWindowInfo& win) {
        return isMacSteamBigPictureWindow(win, steamPids);
    });
}

} // namespace satellite::screen
