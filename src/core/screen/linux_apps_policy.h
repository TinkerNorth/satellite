// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure discovery, environment scrubbing, and /proc detection policy for Linux
// apps (Steam Big Picture across native, Flatpak, Snap, and SteamOS/Gamescope).
#pragma once

#include "core/screen/app_close_policy.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace satellite::screen {

enum class LinuxSteamInstallKind : uint8_t {
    None,
    SteamOsGamescope,
    Native,
    Flatpak,
    Snap,
};

const char* linuxSteamInstallKindName(LinuxSteamInstallKind kind) noexcept;

struct LinuxSteamProbe {
    bool isSteamOs = false;
    bool hasGamescopeDisplay = false;
    std::string nativeSteamBinary; // first executable found among /usr/bin/steam, etc.
    bool hasFlatpakBinary = false;
    bool hasFlatpakSteam = false; // com.valvesoftware.Steam installed
    std::string snapSteamBinary;  // /snap/bin/steam if executable
};

struct LinuxCommand {
    std::string program;
    std::vector<std::string> args; // argv[0..] including program at index 0
    bool operator==(const LinuxCommand&) const = default;
};

struct LinuxSteamPlan {
    LinuxSteamInstallKind kind = LinuxSteamInstallKind::None;
    LinuxCommand launchBigPicture;
    LinuxCommand bringForwardBigPicture;
    LinuxCommand closeBigPicture;
    LinuxCommand forceKillCommand; // populated for Flatpak (`flatpak kill com.valvesoftware.Steam`)
};

struct LinuxProcEntry {
    int pid = 0;
    std::string comm;
    std::vector<std::string> argv; // parsed from /proc/<pid>/cmdline NUL-delimited tokens
    uint64_t startTimeTicks = 0;   // /proc/<pid>/stat field 22 (against PID reuse)
    int ppid = 0;                  // /proc/<pid>/stat field 4
};

struct LinuxWindowInfo {
    std::string title;
    std::string wmClass;
    int pid = 0;
    bool mapped = true;
};

struct LinuxSteamRuntimeSnapshot {
    std::vector<LinuxProcEntry> processes;
    bool windowProbeAvailable = false; // true when X11/XWayland window list was queried
    std::vector<LinuxWindowInfo> windows;
    // Set when steam://close/bigpicture succeeded and no X11 window probe is available,
    // preventing immutable parent /proc/<pid>/cmdline `-gamepadui` from pinning running=true.
    bool bigPictureClosedSignal = false;
};

struct LinuxProcessTarget {
    int pid = 0;
    uint64_t startTimeTicks = 0;
    std::string comm;
    bool operator==(const LinuxProcessTarget&) const = default;
};

// Picks the highest-priority Steam installation and builds the exact commands
// for launching, raising, and gently closing Steam Big Picture.
LinuxSteamPlan planLinuxSteam(const LinuxSteamProbe& probe);

// Scrubs AppImage-injected environment variables (APPDIR, APPIMAGE, ARGV0, OWD,
// and AppImage-internal paths in LD_LIBRARY_PATH / GSETTINGS_SCHEMA_DIR / etc.)
// before spawning external host apps like Steam.
std::vector<std::pair<std::string, std::string>>
scrubAppImageEnvironment(const std::vector<std::pair<std::string, std::string>>& env);

// Splits a NUL-separated /proc/<pid>/cmdline buffer into argv tokens.
std::vector<std::string> parseProcCmdline(std::string_view raw);

// Parses field 22 (starttime in clock ticks) and field 4 (ppid) from a
// /proc/<pid>/stat line, tolerating spaces and parentheses inside comm.
std::optional<uint64_t> parseProcStatStartTime(std::string_view statLine) noexcept;
std::optional<int> parseProcStatPpid(std::string_view statLine) noexcept;

// True when SteamOS Gaming Mode (`gamescope-session`) owns the session.
bool isGamescopeSessionActive(const std::vector<LinuxProcEntry>& processes) noexcept;

// True when a live mapped X11/XWayland window represents Steam Big Picture.
bool isLinuxSteamBigPictureWindow(const LinuxWindowInfo& win,
                                  const std::vector<LinuxProcEntry>& processes) noexcept;

// Authoritative running check: uses live X11/XWayland window state when
// available so immutable `/proc/<pid>/cmdline` `-gamepadui` never stays stuck
// `running=true` after Big Picture closes back to Desktop Steam.
bool evaluateLinuxSteamRunning(const LinuxSteamRuntimeSnapshot& snapshot) noexcept;

// True if a process entry indicates Steam Big Picture (or Gamescope Steam UI)
// is currently running (cmdline-only fallback).
bool isSteamBigPictureRunning(const std::vector<LinuxProcEntry>& processes) noexcept;

// Finds verified non-denylisted target PIDs (with start-time guards) to close
// Steam Big Picture safely without ever touching compositors, PID 1, or self.
// Under Gamescope Gaming Mode, returns only Steam child `reaper` games.
std::vector<LinuxProcessTarget> findSteamCloseTargets(const std::vector<LinuxProcEntry>& processes,
                                                      int selfPid, bool gamescopeActive);

// Finds the PID of a running Steam process. Returns std::nullopt when none is found.
std::optional<int> findSteamProcessPid(const std::vector<LinuxProcEntry>& processes) noexcept;

} // namespace satellite::screen
