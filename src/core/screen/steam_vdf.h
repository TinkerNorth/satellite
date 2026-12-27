// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core Valve KeyValues (libraryfolders.vdf / appmanifest_*.acf) and local
// launcher metadata parsers (Heroic, Lutris, Playnite), Steam runtime/tool
// filtering, offline artwork relative path planning, and /proc environ parsing.
// Zero OS headers: tested identically on macOS, Linux, and Windows.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

struct SteamAppManifest {
    uint64_t appId = 0;
    std::string name;
    std::string installDir;
    uint32_t stateFlags = 0;
    uint64_t lastPlayed = 0;
    uint64_t sizeOnDisk = 0;
    bool fullyInstalled() const noexcept { return (stateFlags & 4U) != 0U; }
};

struct DiscoveredLauncherGame {
    std::string id;     // e.g. "heroic:...", "lutris:...", "playnite:..."
    std::string source; // "heroic" | "lutris" | "playnite"
    std::string name;
    std::string installDir; // optional install directory for running detection
    std::string executable; // optional executable path or launch URI
    std::string artPath;    // optional local offline art file path
    uint64_t lastPlayed = 0;
};

// Parses both modern ("libraryfolders" { "0" { "path" "..." } }) and legacy
// ("0" "/path") Valve libraryfolders.vdf files into deduplicated root paths.
std::vector<std::string> parseSteamLibraryFolders(std::string_view vdfText);

// Parses one Steam appmanifest_<appid>.acf file. Returns std::nullopt when
// appId or name is missing.
std::optional<SteamAppManifest> parseSteamAppManifest(std::string_view acfText);

// True for Steamworks redistributables, Proton builds, Steam Linux Runtimes,
// SteamVR, SDKs, soundtracks, and dedicated servers that should not clutter
// the user's game library.
bool isSteamToolOrRuntime(uint64_t appId, std::string_view name,
                          std::string_view installDir = {}) noexcept;

// Ordered offline candidate relative paths under `<steam>/appcache/librarycache/`
// for `variant` ("capsule" | "hero" | "icon"). Zero network access.
std::vector<std::string> steamArtCandidateRelativePaths(uint64_t appId, std::string_view variant);

// Parses a `"steam:<appid>"` app ID into the numeric Steam AppID.
std::optional<uint64_t> parseSteamAppIdString(std::string_view id) noexcept;

// Parses NUL-delimited Linux `/proc/<pid>/environ` bytes for `SteamAppId=` or
// `SteamGameId=` (ignoring 0).
std::optional<uint64_t> parseProcEnvironSteamAppId(std::string_view environBytes) noexcept;

// Parses Heroic Games Launcher installed.json (Legendary / GOG / Nile formats).
std::vector<DiscoveredLauncherGame> parseHeroicInstalledJson(std::string_view jsonText);

// Parses one Playnite game library JSON entry (`games/<guid>.json`).
std::optional<DiscoveredLauncherGame> parsePlayniteGameJson(std::string_view jsonText);

// Parses Lutris game config JSON / cached games list (`[{"slug":...,"name":...}]`).
std::vector<DiscoveredLauncherGame> parseLutrisGamesJson(std::string_view jsonText);

} // namespace satellite::screen
