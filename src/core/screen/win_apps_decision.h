// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Windows app-detection and running-state decision over an immutable
// snapshot of installed products, running processes, top-level windows and
// monitors. Free of Win32 headers so every CI platform tests it.
#pragma once

#include "core/screen/app_close_policy.h"
#include "core/screen/app_table.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

// Steam Big Picture detection, launch and close heuristics.
inline constexpr std::string_view STEAM_APP_ID = "steamBigPicture";
inline constexpr std::string_view STEAM_APP_KIND = "steamBigPicture";
inline constexpr std::string_view STEAM_APP_NAME = "Steam Big Picture";
inline constexpr std::string_view STEAM_REG_SUBKEY = R"(Software\Valve\Steam)";
inline constexpr std::string_view STEAM_REG_PATH_VALUE = "SteamPath";
inline constexpr std::string_view STEAM_REG_LANGUAGE_VALUE = "Language";
inline constexpr std::string_view STEAM_OPEN_URI = "steam://open/bigpicture";
inline constexpr std::string_view STEAM_CLOSE_URI = "steam://close/bigpicture";
inline constexpr std::string_view STEAM_MAIN_EXE = "steam.exe";
inline constexpr std::string_view STEAM_SHUTDOWN_ARGS = "-shutdown";
inline constexpr std::string_view STEAM_HELPER_EXE = "steamwebhelper.exe";
inline constexpr std::string_view STEAM_BP_WINDOW_CLASS = "SDL_app";
inline constexpr std::string_view STEAM_BP_DEFAULT_TITLE = "Steam Big Picture Mode";
inline constexpr std::string_view STEAM_LOCALIZATION_REL_DIR = R"(steamui\localization)";
inline constexpr std::string_view STEAM_LOCALIZATION_FILE_PREFIX = "steamui_";
inline constexpr std::string_view STEAM_LOCALIZATION_FILE_SUFFIX = "-json.js";
inline constexpr std::string_view STEAM_LOCALIZATION_TITLE_KEY = "SP_WindowTitle_BigPicture";
inline constexpr int64_t STEAM_ENTER_HYSTERESIS_MS = 750;
inline constexpr int64_t STEAM_LEAVE_HYSTERESIS_MS = 2500;
inline constexpr int64_t STEAM_CLOSING_LEAVE_HYSTERESIS_MS = 500;
inline constexpr int32_t MONITOR_COVER_TOLERANCE_PX = 4;

// Playnite detection, launch and close heuristics.
inline constexpr std::string_view PLAYNITE_APP_ID = "playnite";
inline constexpr std::string_view PLAYNITE_APP_KIND = "playnite";
inline constexpr std::string_view PLAYNITE_APP_NAME = "Playnite";
inline constexpr std::string_view PLAYNITE_FULLSCREEN_EXE = "Playnite.FullscreenApp.exe";
inline constexpr std::string_view PLAYNITE_DESKTOP_EXE = "Playnite.DesktopApp.exe";
inline constexpr std::string_view PLAYNITE_LAUNCH_ARGS =
    "--startfullscreen --hidesplashscreen --nolibupdate";
inline constexpr std::string_view PLAYNITE_SHUTDOWN_ARGS = "--shutdown";
inline constexpr std::string_view PLAYNITE_URI_REG_SUBKEY =
    R"(Software\Classes\Playnite\shell\open\command)";
inline constexpr std::string_view PLAYNITE_UNINSTALL_REG_SUBKEY =
    R"(Software\Microsoft\Windows\CurrentVersion\Uninstall)";
inline constexpr std::string_view PLAYNITE_UNINSTALL_WOW64_REG_SUBKEY =
    R"(Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall)";
inline constexpr std::string_view PLAYNITE_DEFAULT_LOCAL_SUBDIR = "Playnite";

// Slow watchdog poll backstop used alongside window and process events, and
// short fast-poll cadence armed right after a close request (D-96).
inline constexpr uint32_t WIN_APPS_WATCHDOG_POLL_MS = 5000;
inline constexpr uint32_t WIN_APPS_FAST_POLL_MS = 200;
inline constexpr int64_t WIN_APPS_FAST_POLL_WINDOW_MS = 10'000;

struct WinRect {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;

    bool operator==(const WinRect&) const = default;
};

struct WinMonitorInfo {
    WinRect rect;
    bool primary = false;
};

struct WinProcessInfo {
    uint32_t pid = 0;
    std::string imagePath;
};

struct WinProcessIdentity {
    uint32_t pid = 0;
    uint64_t createTime100ns = 0;
    std::string imagePath;

    bool operator==(const WinProcessIdentity&) const = default;
};

struct WinWindowInfo {
    uint64_t hwnd = 0;
    uint32_t ownerPid = 0;
    std::string className;
    std::string title;
    bool visible = false;
    WinRect rect;
    bool cloaked = false;
};

enum class WinInstallSource : uint8_t {
    None,
    SteamRegistry,
    RunningProcess,
    UriHandler,
    UninstallRegistry,
    DefaultLocalAppData,
};

struct WinInstalledProduct {
    std::string id;
    std::string installDir;
    std::string executable;
    WinInstallSource source = WinInstallSource::None;
    std::vector<std::string> localizedTitles;
};

struct WinAppsSnapshot {
    std::vector<WinInstalledProduct> installedProducts;
    std::vector<WinProcessInfo> processes;
    std::vector<WinWindowInfo> topLevelWindows;
    std::vector<WinMonitorInfo> monitors;
};

enum class WinMatchReason : uint8_t {
    None,
    AlwaysRunning,
    WindowTitleMatch,
    WindowCoversMonitor,
    ProcessRunning,
};

struct WinAppEvaluation {
    std::string id;
    std::string kind;
    std::string name;
    bool offered = false;
    bool rawRunning = false;
    bool running = false;
    WinInstallSource installSource = WinInstallSource::None;
    std::string detectedPath;
    WinMatchReason matchReason = WinMatchReason::None;
    uint32_t matchedPid = 0;
    uint64_t matchedHwnd = 0;
    std::string matchedWindowClass;
    std::string matchedWindowTitle;

    bool operator==(const WinAppEvaluation&) const = default;
};

struct WinAppsEvaluation {
    std::vector<WinAppEvaluation> details;
    std::vector<FoundApp> listed;
};

struct HysteresisState {
    bool confirmed = false;
    std::optional<int64_t> pendingSinceMs;

    bool operator==(const HysteresisState&) const = default;
};

const char* winInstallSourceName(WinInstallSource source) noexcept;
const char* winMatchReasonName(WinMatchReason reason) noexcept;

bool asciiEqualCi(std::string_view a, std::string_view b) noexcept;
bool asciiStartsWithCi(std::string_view text, std::string_view prefix) noexcept;
std::string_view winPathFileName(std::string_view path) noexcept;
std::string winPathDirectory(std::string_view path);
bool winPathIsUnderDirectory(std::string_view path, std::string_view dir) noexcept;
std::string extractWinExePathFromCommandLine(std::string_view commandLine);

// Parses SP_WindowTitle_BigPicture from Steam's steamui_*-json.js (webpack
// JSON.parse('...') wrapper or plain JSON). Returns nullopt if absent/malformed.
std::optional<std::string> parseSteamBigPictureTitle(std::string_view localizationContent);

bool rectCoversMonitor(const WinRect& window, const WinRect& monitor,
                       int32_t tolerancePx = MONITOR_COVER_TOLERANCE_PX) noexcept;

bool stepHysteresis(HysteresisState& state, bool rawRunning, int64_t nowMs, int64_t enterMs,
                    int64_t leaveMs) noexcept;
std::optional<int64_t> hysteresisNextTransitionMs(const HysteresisState& state, int64_t enterMs,
                                                  int64_t leaveMs) noexcept;

// Pure process-identity checks used before WM_CLOSE or TerminateProcess.
bool isWinProcessTargetSafe(const WinProcessIdentity& target, uint32_t selfPid,
                            std::string_view expectedExeName,
                            std::string_view expectedDir = {}) noexcept;
bool winProcessIdentityMatches(const WinProcessIdentity& before,
                               const WinProcessIdentity& after) noexcept;

// Evaluates which apps are offered and running from an immutable snapshot.
// When `seedInitial` is true, Steam's hysteresis starts at rawRunning immediately.
// When `closingSteam` is true, leave hysteresis shortens to STEAM_CLOSING_LEAVE_HYSTERESIS_MS.
WinAppsEvaluation evaluateWinAppsSnapshot(const WinAppsSnapshot& snapshot,
                                          HysteresisState& steamHysteresis, int64_t nowMs,
                                          bool seedInitial = false, bool closingSteam = false);

} // namespace satellite::screen
