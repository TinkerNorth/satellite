// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core offline multi-launcher metadata parsers (Steam text & binary VDF,
// Playnite 9/10 LiteDB v5 BSON + Playnite 8 JSON, Heroic Games Launcher,
// Lutris YAML/JSON, Epic .item, GOG goggame-*.info, Xbox MicrosoftGame.config,
// XDG .desktop), image magic-byte sniffer, and SHA-256 helper.
// Zero OS headers: tested identically on macOS, Linux, and Windows.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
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

struct SteamLocalConfigEntry {
    uint64_t appId = 0;
    uint32_t playtimeMinutes = 0;
    uint32_t playtime2wksMinutes = 0;
    uint64_t lastPlayed = 0;
    std::string launchOptions;
};

struct SteamShortcut {
    uint32_t appId32 = 0;
    uint64_t launchAppId64 = 0; // (uint64_t(appId32) << 32) | 0x02000000ULL
    std::string appName;
    std::string exe;
    std::string startDir;
    std::string icon;
    std::string launchOptions;
    uint64_t lastPlayTime = 0;
    std::vector<std::string> tags;
};

struct DiscoveredLauncherGame {
    std::string id;     // e.g. "heroic:...", "lutris:...", "playnite:...", "epic:...", "gog:..."
    std::string source; // "heroic" | "lutris" | "playnite" | "epic" | "gog" | "xbox" | "custom"
    std::string name;
    std::string installDir; // optional install directory for running detection
    std::string executable; // optional executable path or launch URI
    std::string artPath;    // optional local offline cover art path (never http/https)
    uint64_t lastPlayed = 0;
    // Additive D-104 metadata fields (all default-initialized).
    std::string sortTitle;
    std::string runner; // e.g. "legendary" | "gog" | "nile" | "sideload" | "wine"
    std::string slug;
    std::string heroArtPath;
    std::string logoArtPath;
    std::string iconArtPath;
    uint32_t playtimeMinutes = 0;
    uint64_t sizeOnDiskBytes = 0;
    uint16_t releaseYear = 0;
    std::vector<std::string> genres;
    bool favorite = false;
    bool hidden = false;
    bool installed = true;
};

struct PlayniteGameRecord {
    std::string guid;
    std::string name;
    std::string sortTitle;
    bool installed = false;
    bool hidden = false;
    bool favorite = false;
    std::string installDir;
    uint32_t playtimeMinutes = 0;
    uint64_t lastPlayed = 0; // Unix epoch seconds
    uint16_t releaseYear = 0;
    std::string sourceId;
    std::vector<std::string> genreIds;
    std::vector<std::string> platformIds;
    std::string coverImage;      // local relative path only (remote URLs rejected)
    std::string backgroundImage; // local relative path only (remote URLs rejected)
    std::string iconImage;       // local relative path only (remote URLs rejected)
};

struct HeroicLibraryMeta {
    std::string appName;
    std::string title;
    std::string runner;
    uint16_t releaseYear = 0;
    std::vector<std::string> genres;
    std::string coverCacheHash;      // sha256(art_cover) -> images-cache/<hash>
    std::string squareCacheHash;     // sha256(art_square) -> images-cache/<hash>
    std::string logoCacheHash;       // sha256(art_logo) -> images-cache/<hash>
    std::string backgroundCacheHash; // sha256(art_background) -> images-cache/<hash>
};

struct HeroicTimestampEntry {
    uint64_t firstPlayed = 0;
    uint64_t lastPlayed = 0;
    uint32_t totalPlayedMinutes = 0;
};

struct EpicManifestItem {
    std::string appName;
    std::string displayName;
    std::string installLocation;
    std::string launchExecutable;
    std::string catalogNamespace;
    std::string catalogItemId;
    uint64_t installSize = 0;

    std::string launchUri() const;
};

struct GogGameInfo {
    std::string gameId;
    std::string name;
    std::string primaryExecutable;
    std::string primaryArguments;
    std::string workingDir;
};

struct XboxGameConfig {
    std::string displayName;
    std::string identityName;
    std::string executableName;
    std::string executableId;
    std::string square480Logo;
    std::string square150Logo;
    std::string splashScreenImage;
    std::string storeLogo;
};

struct XdgDesktopGameEntry {
    std::string id; // "xdg:<stem>"
    std::string name;
    std::string execCommand;
    std::string iconName;
    std::string workingDir;
};

// ---- Security & Image Magic-Byte Helpers ------------------------------------

// Strictly sniffs verified image magic bytes:
//   JPEG (FF D8 FF) -> "image/jpeg"
//   PNG  (89 50 4E 47 0D 0A 1A 0A) -> "image/png"
//   WebP (RIFF....WEBP) -> "image/webp"
// Returns empty string_view for anything else.
std::string_view sniffImageContentType(std::span<const uint8_t> bytes) noexcept;
std::string_view sniffImageContentType(std::string_view bytes) noexcept;

// True when `value` starts with any URI scheme (http://, https://, ftp://, file://,
// smb://, data:, file:, etc.) or a Windows UNC/SMB share (`\\...`, `//...`, `\\?\UNC\...`),
// while still allowing local Windows drive-letter paths (`C:\...`, `C:/...`).
// Used to enforce D-104's strictly offline & local-path artwork law.
bool isRemoteUrl(std::string_view value) noexcept;

// Pure FIPS 180-4 SHA-256 lowercase 64-char hex digest (zero external deps).
std::string sha256HexLower(std::string_view input);

// Computes Heroic's local `images-cache/<sha256>` filename for a cached URL.
// Never performs any network request.
std::string heroicImageCacheFilename(std::string_view url);

// ---- Steam Parsers ----------------------------------------------------------

// Parses both modern ("libraryfolders" { "0" { "path" "..." } }) and legacy
// ("0" "/path") Valve libraryfolders.vdf files into deduplicated root paths.
std::vector<std::string> parseSteamLibraryFolders(std::string_view vdfText);

// Parses one Steam appmanifest_<appid>.acf file. Returns std::nullopt when
// appId or name is missing.
std::optional<SteamAppManifest> parseSteamAppManifest(std::string_view acfText);

// Parses `<steam>/userdata/<uid>/config/localconfig.vdf` extracting per-app
// Playtime (minutes), Playtime2wks, LastPlayed, and LaunchOptions.
std::unordered_map<uint64_t, SteamLocalConfigEntry>
parseSteamLocalConfigVdf(std::string_view vdfText);

// Computes Steam's 64-bit launch AppID for a non-Steam shortcut:
// `steam://rungameid/<id64>`.
uint64_t computeSteamShortcutId64(uint32_t appId32) noexcept;

// Computes Steam's legacy CRC-32-based 32-bit shortcut AppID when a shortcut
// record lacks an explicit `appid` field.
uint32_t computeSteamShortcutLegacyAppId32(std::string_view exe, std::string_view appName);

// Parses binary `<steam>/userdata/<uid>/config/shortcuts.vdf` safely with strict
// bounds and depth checks.
std::vector<SteamShortcut> parseSteamShortcutsVdf(std::span<const uint8_t> bytes);
std::vector<SteamShortcut> parseSteamShortcutsVdf(std::string_view bytes);

// True for Steamworks redistributables, Proton builds, Steam Linux Runtimes,
// SteamVR, SDKs, soundtracks, and dedicated servers that should not clutter
// the user's game library.
bool isSteamToolOrRuntime(uint64_t appId, std::string_view name,
                          std::string_view installDir = {}) noexcept;

// True when `dirName` is a modern 2024+ Steam 40-character hexadecimal SHA-1
// subfolder inside `appcache/librarycache/<appid>/`.
bool isSteamHashedCacheSubdirName(std::string_view dirName) noexcept;

// Ordered offline candidate filenames inside `userdata/<uid>/config/grid/` for
// `variant` ("cover" | "capsule" | "hero" | "logo" | "icon").
std::vector<std::string> steamCustomGridCandidateNames(uint64_t appIdOrU32,
                                                       std::string_view variant);

// Ordered offline candidate filenames inside a 2024+ hashed subfolder
// `appcache/librarycache/<id>/<40-hex-sha1>/` for `variant`.
std::vector<std::string> steamHashedCacheFileNames(std::string_view variant);

// Ordered offline candidate relative paths under `<steam>/appcache/librarycache/`
// for `variant` ("cover" | "capsule" | "hero" | "logo" | "icon"). Zero network access.
std::vector<std::string> steamArtCandidateRelativePaths(uint64_t appId, std::string_view variant);

// Same as above, prioritizing modern 2024+ hashed subfolders `<id>/<sha1>/...`
// ahead of legacy direct `<id>/*` and flat `<id>_*` paths.
std::vector<std::string>
steamArtCandidateRelativePaths(uint64_t appId, std::string_view variant,
                               const std::vector<std::string>& hashedSubdirs);

// Parses a `"steam:<appid>"` app ID into the numeric Steam AppID.
std::optional<uint64_t> parseSteamAppIdString(std::string_view id) noexcept;

// Parses NUL-delimited Linux `/proc/<pid>/environ` bytes for `SteamAppId=` or
// `SteamGameId=` (ignoring 0).
std::optional<uint64_t> parseProcEnvironSteamAppId(std::string_view environBytes) noexcept;

// ---- Playnite 9/10 LiteDB v5 & Playnite 8 JSON Parsers ----------------------

// Parses Playnite 9/10 `config.json` and extracts `DatabasePath` if present.
std::optional<std::string> parsePlayniteConfigDatabasePath(std::string_view configJsonText);

// Pure, fuzz-safe, read-only LiteDB v5 page + BSON parser for Playnite 9/10
// `games.db` snapshots. Strictly rejects `http://`/`https://` remote art URLs.
std::vector<PlayniteGameRecord> parsePlayniteLiteDbGames(std::span<const uint8_t> dbBytes);

// Pure, fuzz-safe, read-only LiteDB v5 named-reference parser for Playnite 9/10
// `sources.db`, `platforms.db`, and `genres.db` (`guid -> Name`).
std::unordered_map<std::string, std::string>
parsePlayniteLiteDbNamedRefs(std::span<const uint8_t> dbBytes);

// Parses one Playnite 8 game library JSON entry (`games/<guid>.json`).
std::optional<DiscoveredLauncherGame> parsePlayniteGameJson(std::string_view jsonText);

// ---- Heroic Games Launcher Parsers ------------------------------------------

// Parses Heroic Games Launcher installed.json (Legendary / GOG / Nile formats).
std::vector<DiscoveredLauncherGame> parseHeroicInstalledJson(std::string_view jsonText,
                                                             std::string_view runner = {});

// Parses Heroic `store_cache/*_library.json` (Legendary / GOG / Nile) extracting
// title, genres, releaseYear, and local SHA-256 `images-cache/` filenames.
std::unordered_map<std::string, HeroicLibraryMeta>
parseHeroicLibraryCacheJson(std::string_view jsonText, std::string_view runner = {});

// Parses Heroic `store/timestamp.json` (`firstPlayed`, `lastPlayed`, `totalPlayed`).
std::unordered_map<std::string, HeroicTimestampEntry>
parseHeroicTimestampJson(std::string_view jsonText);

// Parses Heroic `sideload_apps/library.json`.
std::vector<DiscoveredLauncherGame> parseHeroicSideloadJson(std::string_view jsonText);

// ---- Lutris, Epic, GOG, Xbox & XDG .desktop Parsers -------------------------

// Parses Lutris game config JSON / cached games list (`[{"slug":...,"name":...}]`).
std::vector<DiscoveredLauncherGame> parseLutrisGamesJson(std::string_view jsonText);

// Parses one Lutris YAML game config (`~/.config/lutris/games/*.yml`).
std::optional<DiscoveredLauncherGame> parseLutrisYamlGame(std::string_view yamlText,
                                                          std::string_view filenameStem = {});

// Parses one native Epic Games Launcher manifest (`Manifests/*.item` JSON).
std::optional<EpicManifestItem> parseEpicManifestItem(std::string_view jsonText);

// Parses one native GOG Galaxy game info file (`goggame-<id>.info` JSON).
std::optional<GogGameInfo> parseGogGameInfo(std::string_view jsonText);

// Parses one Xbox / PC Game Pass `MicrosoftGame.config` XML manifest.
std::optional<XboxGameConfig> parseXboxMicrosoftGameConfig(std::string_view xmlText);

// Parses one Linux XDG `.desktop` entry if it is a launchable `Categories=Game`
// application (`NoDisplay!=true`, `Hidden!=true`).
std::optional<XdgDesktopGameEntry> parseXdgDesktopGameEntry(std::string_view desktopText,
                                                            std::string_view filenameStem);

} // namespace satellite::screen
