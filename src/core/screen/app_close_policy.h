// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure OS-independent safety denylist, app close state machine vocabulary, and
// platform-free window/query helpers for reliable app closing (D-96).
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

enum class AppCloseState : uint8_t {
    None,
    Closing,
    StillRunning,
};

constexpr const char* appCloseStateName(AppCloseState state) noexcept {
    switch (state) {
    case AppCloseState::None:
        return "none";
    case AppCloseState::Closing:
        return "closing";
    case AppCloseState::StillRunning:
        return "stillRunning";
    }
    return "none";
}

// Outcome of asking a platform apps port to close a target app.
enum class AppCloseAttempt : uint8_t {
    Requested,      // close request dispatched; watch for app exit within the grace window
    Refused,        // target is denylisted or immediately refused close -> escalate to stillRunning
    AlreadyStopped, // target was already gone or exited before returning
};

// D-96 graceful close window before transitioning `closing` -> `stillRunning`.
inline constexpr uint64_t APP_CLOSE_GRACE_US = 8'000'000;

// Hard OS-shell, compositor, desktop, and Satellite denylist. Closing or
// terminating any matching app ID, process name, or bundle ID is refused even
// when `force=true`.
inline constexpr std::array<std::string_view, 30> OS_SHELL_DENYLIST = {
    "desktop",
    "explorer.exe",
    "dwm.exe",
    "csrss.exe",
    "winlogon.exe",
    "svchost.exe",
    "finder",
    "com.apple.finder",
    "dock",
    "com.apple.dock",
    "windowserver",
    "loginwindow",
    "com.apple.loginwindow",
    "systemd",
    "init",
    "kwin_wayland",
    "kwin_x11",
    "gnome-shell",
    "mutter",
    "plasmashell",
    "sway",
    "hyprland",
    "xorg",
    "xwayland",
    "gamescope-session",
    "gamescope",
    "pipewire",
    "satellite",
    "satellite.exe",
    "com.tinkernorth.satellite",
};

// Steam runtime core binaries that must never be killed when closing an individual game.
bool isSteamCoreProcess(std::string_view nameOrPath) noexcept;

// Guard for closing individual discovered games (blocks OS shells AND Steam core).
bool isGameProcessKillSafe(int64_t pid, int64_t selfPid, std::string_view processNameOrPath,
                           std::string_view bundleId = {}) noexcept;

constexpr std::span<const std::string_view> osShellDenylist() noexcept { return OS_SHELL_DENYLIST; }

// True when `appId` is empty, `"desktop"`, or matches a denylisted OS-shell id.
bool isAppIdDenylisted(std::string_view appId) noexcept;

// True when the base executable/process name extracted from `nameOrPath`
// matches a denylisted OS shell, compositor, init, or Satellite process
// (including Linux 15-character /proc/<pid>/comm truncation of gamescope-session).
bool isProcessNameDenylisted(std::string_view nameOrPath) noexcept;

// True when `bundleId` matches a denylisted macOS system bundle or Satellite.
bool isBundleIdDenylisted(std::string_view bundleId) noexcept;

// Guard invoked before any graceful termination or force kill on every OS.
// Refuses PID <= 1, Satellite's own PID, denylisted process names, and
// denylisted bundle IDs.
bool isProcessKillSafe(int64_t pid, int64_t selfPid, std::string_view processNameOrPath,
                       std::string_view bundleId = {}) noexcept;

// Parses the `?force=` query parameter (`true` / `1`, case-insensitive).
bool parseForceQueryParam(std::string_view value) noexcept;

// Pure snapshot of an on-screen macOS window for Steam Big Picture detection.
struct MacWindowInfo {
    int32_t ownerPid = 0;
    std::string ownerName;
    std::string title;
    int32_t layer = 0;
    bool onScreen = false;
    double width = 0.0;
    double height = 0.0;
    double displayWidth = 0.0;
    double displayHeight = 0.0;
};

bool isMacSteamBigPictureWindow(const MacWindowInfo& win,
                                const std::vector<int32_t>& steamPids) noexcept;

bool isMacSteamBigPictureRunning(bool steamProcessRunning, bool windowListAvailable,
                                 const std::vector<MacWindowInfo>& windows,
                                 const std::vector<int32_t>& steamPids) noexcept;

} // namespace satellite::screen
