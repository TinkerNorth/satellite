// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure discovery, environment scrubbing, and /proc detection policy for Linux
// apps (Steam Big Picture across native, Flatpak, Snap, and SteamOS/Gamescope).
#pragma once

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
};

struct LinuxProcEntry {
    int pid = 0;
    std::string comm;
    std::vector<std::string> argv; // parsed from /proc/<pid>/cmdline NUL-delimited tokens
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

// True if a process entry indicates Steam Big Picture (or Gamescope Steam UI)
// is currently running.
bool isSteamBigPictureRunning(const std::vector<LinuxProcEntry>& processes) noexcept;

// Finds the PID of a running Steam process if a gentle SIGTERM fallback is ever
// needed (never SIGKILL). Returns std::nullopt when none is found.
std::optional<int> findSteamProcessPid(const std::vector<LinuxProcEntry>& processes) noexcept;

} // namespace satellite::screen
