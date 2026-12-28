// SPDX-License-Identifier: LGPL-3.0-or-later

// Hardened, decoupled background game-library indexer and 32 MiB LRU artwork
// cache (D-104).
//
// Security & hot-path invariants:
//   * Runs scans on ThreadRole::Background with >= 5 s debounce.
//   * Own leaf TrackedMutex("library.cache") — NEVER nested with screen.state
//     or gamestream.*, NEVER held across disk I/O, NEVER touches onPortSince_.
//   * Never interpolates request {id} or launcher metadata into file paths:
//     every indexed file passes weakly_canonical(), strict component-prefix
//     containment inside an explicit trusted root, regular-file check,
//     <= 4 MiB cap, and magic-byte sniffing (JPEG / PNG / WebP).
//   * Publishes an immutable std::shared_ptr<const LibrarySnapshot> shared by
//     list() and library(), eliminating duplicate full-disk rescans.
#pragma once

#include "core/screen/app_table.h"
#include "core/screen/apps_port.h"
#include "core/screen/steam_vdf.h"
#include "core/tracked_mutex.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace satellite::screen {

inline constexpr size_t MAX_ART_FILE_BYTES = size_t{4} * 1024U * 1024U;   // 4 MiB
inline constexpr size_t MAX_ART_CACHE_BYTES = size_t{32} * 1024U * 1024U; // 32 MiB
inline constexpr auto DEFAULT_LIBRARY_SCAN_DEBOUNCE = std::chrono::seconds(5);

// Candidate artwork produced during a background scan. Strictly validated by
// LibraryIndexService before entering the immutable LibrarySnapshot.
struct ArtCandidate {
    std::filesystem::path filePath;
    std::filesystem::path trustedRoot; // mandatory for path-based candidates
    // Optional pre-rendered validated image bytes (e.g., macOS .icns -> PNG).
    // Still checked against MAX_ART_FILE_BYTES and sniffImageContentType().
    std::string inlineBytes;
    std::string inlineEtag;
};

struct ScannedAppEntry {
    FoundApp app;
    // Indexed by appArtVariantIndex(AppArtVariant): Cover/Capsule, Hero, Logo, Icon.
    std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT> artCandidates;
};

struct LibraryScanResult {
    std::vector<ScannedAppEntry> entries;
    std::vector<std::filesystem::path> trustedRoots;
};

struct IndexedArtSlot {
    bool available = false;
    std::filesystem::path canonicalPath;
    std::string contentType; // verified magic bytes: image/jpeg | image/png | image/webp
    std::string etag;        // strong quoted ETag
    std::string aspect;      // "2:3" | "16:9" | "" | "1:1"
    uint64_t sizeBytes = 0;
    std::string inlineBytes;
};

struct IndexedArtEntry {
    std::array<IndexedArtSlot, APP_ART_VARIANT_COUNT> variants;
};

struct LibrarySnapshot {
    uint64_t catalogVersion = 0;
    std::vector<FoundApp> apps; // deterministically sorted via sortLibraryApps()
    std::unordered_map<std::string, IndexedArtEntry> artIndex;
};

// Component-wise canonical prefix check: true iff `canonicalPath` is strictly
// inside `canonicalRoot` (rejects sibling prefixes like `/root2/file` and `..`).
bool isCanonicalPathWithinRoot(const std::filesystem::path& canonicalPath,
                               const std::filesystem::path& canonicalRoot);

// Validates a single ArtCandidate against all D-104 security invariants:
// canonical containment, regular-file check, <= 4 MiB cap, and magic-byte sniffing.
std::optional<IndexedArtSlot> validateArtCandidate(const ArtCandidate& candidate,
                                                   AppArtVariant variant);

class LibraryIndexService {
  public:
    using ScanFn = std::function<LibraryScanResult()>;

    struct Config {
        std::chrono::milliseconds scanDebounce = DEFAULT_LIBRARY_SCAN_DEBOUNCE;
        size_t maxCacheBytes = MAX_ART_CACHE_BYTES;
        std::function<void(uint64_t catalogVersion)> onSnapshotUpdated{};
    };

    explicit LibraryIndexService(ScanFn scanFn);
    LibraryIndexService(ScanFn scanFn, Config config);
    ~LibraryIndexService();
    LibraryIndexService(const LibraryIndexService&) = delete;
    LibraryIndexService& operator=(const LibraryIndexService&) = delete;

    // Starts the ThreadRole::Background worker thread (idempotent).
    void start();
    // Stops and joins the background worker cleanly (idempotent).
    void stop();

    // Schedules a background scan. `immediate == false` debounces by scanDebounce (>= 5 s).
    void requestRefresh(bool immediate = false);

    // Executes one scan synchronously (outside library.cache) and publishes a new
    // immutable LibrarySnapshot. Safe to call before start() or in unit tests.
    std::shared_ptr<const LibrarySnapshot> scanNow();

    // Ensures at least one scan has populated the snapshot (no-op once seeded).
    std::shared_ptr<const LibrarySnapshot> ensureInitialScan();

    // Returns the current immutable snapshot (short leaf lock only).
    std::shared_ptr<const LibrarySnapshot> snapshot() const;

    // Serves artwork from the 32 MiB RAM LRU cache or pre-validated canonical file.
    // Never interpolates `appId` into paths, never holds library.cache across disk I/O,
    // and supports conditional GET ETag -> ArtLookupStatus::NotModified (304).
    ArtLookupResult getArt(const std::string& appId, AppArtVariant variant,
                           std::string_view ifNoneMatch = {}, bool allowFallback = true) const;
    ArtLookupResult getArt(const std::string& appId, std::string_view variantName,
                           std::string_view ifNoneMatch = {}, bool allowFallback = true) const;

    size_t cacheBytesUsed() const;
    size_t cacheEntryCount() const;
    void clearArtCache();

  private:
    struct CacheKey {
        std::string appId;
        uint8_t variant = 0;
        std::string etag;

        bool operator==(const CacheKey&) const = default;
    };

    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const noexcept;
    };

    struct CacheNode {
        CacheKey key;
        AppArtFile file;
    };

    void workerLoop();
    std::shared_ptr<const LibrarySnapshot> buildSnapshot(LibraryScanResult&& raw,
                                                         uint64_t nextVersion) const;

    ScanFn scanFn_;
    Config config_;

    // Leaf mutex ONLY: never acquires another mutex and never held across disk I/O.
    mutable TrackedMutex cacheMutex_{"library.cache"};
    std::shared_ptr<const LibrarySnapshot> snapshot_;
    uint64_t nextVersion_ = 1;
    mutable std::list<CacheNode> lruOrder_;
    mutable std::unordered_map<CacheKey, std::list<CacheNode>::iterator, CacheKeyHash> lruMap_;
    mutable size_t cacheBytes_ = 0;

    // Separate worker-signaling mutex (never nested with library.cache).
    std::mutex workerMutex_;
    std::condition_variable workerCv_;
    bool stopping_ = false;
    bool scanPending_ = false;
    std::chrono::steady_clock::time_point scanDueAt_{};
    std::thread worker_;
    std::atomic<bool> started_{false};
    std::mutex initialScanMutex_;
};

// ---- Pure Cross-Platform Offline Launcher Directory Scanners ----------------
// Built solely on std::filesystem + steam_vdf.h so every OS port shares the exact
// same discovery & artwork-priority logic and every scanner is unit-tested on all OSes.

struct LauncherScanContext {
    std::vector<ScannedAppEntry> entries;
    std::unordered_set<std::string> seenAppIds;
    std::unordered_map<std::string, std::string> installDirs; // appId -> install dir
    std::unordered_map<std::string, std::string> launchUris;  // appId -> URI (playnite/heroic/epic)
    std::unordered_map<std::string, std::string>
        launchExes; // appId -> executable path (gog/lutris)
    std::unordered_map<std::string, std::string> launchArgs; // appId -> optional args
    std::unordered_map<std::string, std::string> xboxAumids; // appId -> PackageFamilyName!AppId
};

// Resolves all 4 Steam artwork variants (cover, hero, logo, icon) in priority order:
//   (1) user custom grids -> (2) 2024+ 40-hex hashed librarycache -> (3) legacy flat/direct.
std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT>
resolveSteamArtCandidates(const std::filesystem::path& steamRoot, uint64_t appId,
                          const std::vector<std::filesystem::path>& userGridDirs);

// Resolves artwork for a non-Steam shortcut (`grid/<u32_appid>*` + local shortcut icon
// strictly contained inside `steamRoot`, `userGridDirs`, or `appTrustedRoots`).
std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT>
resolveSteamShortcutArtCandidates(uint32_t appId32, const std::string& shortcutIconPath,
                                  const std::vector<std::filesystem::path>& userGridDirs,
                                  const std::filesystem::path& steamRoot = {},
                                  const std::vector<std::filesystem::path>& appTrustedRoots = {});

// Scans a Steam root directory: libraryfolders.vdf, appmanifest_*.acf,
// userdata/*/config/localconfig.vdf, userdata/*/config/shortcuts.vdf, and all 4 art variants.
void scanSteamRootDirectory(const std::filesystem::path& steamRoot, LauncherScanContext& ctx);

// Builds Playnite 9/10 scanned entries from pre-read LiteDB v5 buffers (allowing
// Windows to read via FILE_SHARE_READ|WRITE|DELETE copy-on-read snapshot).
void buildPlayniteScannedEntries(const std::filesystem::path& dbRoot,
                                 std::span<const uint8_t> gamesDbBytes,
                                 std::span<const uint8_t> sourcesDbBytes,
                                 std::span<const uint8_t> genresDbBytes, LauncherScanContext& ctx);

// Scans a Playnite database root: LiteDB v5 (`games.db`, `sources.db`, `genres.db`)
// with Playnite 8 `games/*.json` fallback.
void scanPlayniteDatabaseDirectory(const std::filesystem::path& dbRoot, LauncherScanContext& ctx);

// Scans a Heroic Games Launcher config root (Legendary, GOG, Nile, sideload,
// store_cache, timestamp.json, and extensionless images-cache/<sha256>).
void scanHeroicConfigDirectory(const std::filesystem::path& heroicRoot, LauncherScanContext& ctx);

// Scans Lutris YAML configs (`~/.config/lutris/games/*.yml`) + local coverart/banners/icons.
void scanLutrisDirectories(const std::filesystem::path& configGamesDir,
                           const std::filesystem::path& cacheDir,
                           const std::filesystem::path& hicolorIconsDir, LauncherScanContext& ctx);

// Scans native Epic Games Launcher `Manifests/*.item` directory.
void scanEpicManifestsDirectory(const std::filesystem::path& manifestsDir,
                                LauncherScanContext& ctx);

// Scans a native GOG game installation directory for `goggame-*.info` + offline webcache art.
void scanGogInstallDirectory(const std::filesystem::path& installDir,
                             const std::filesystem::path& webcacheRoot, LauncherScanContext& ctx);

// Scans one Xbox / PC Game Pass GDK package root containing `MicrosoftGame.config`.
void scanXboxPackageRoot(const std::filesystem::path& packageRoot,
                         const std::string& packageFamilyName, LauncherScanContext& ctx);

// Reads a local file safely with an upper size bound (pure std::ifstream).
std::string readBoundedFile(const std::filesystem::path& path, size_t maxBytes);

} // namespace satellite::screen
