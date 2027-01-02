// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/byte_order.h"
#include "core/file_util.h"
#include "core/screen/library_index.h"
#include "core/sha256_provider.h"
#include "net/sha256_util.h"
#include "test_util.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace satellite;
using namespace satellite::screen;

namespace {

std::string makeFakePng(size_t totalBytes, char fillByte = 'P') {
    std::string out;
    out.reserve(std::max<size_t>(totalBytes, 16U));
    const unsigned char sig[8] = {0x89U, 'P', 'N', 'G', 0x0DU, 0x0AU, 0x1AU, 0x0AU};
    out.append(reinterpret_cast<const char*>(sig), 8U);
    if (totalBytes > out.size()) out.append(totalBytes - out.size(), fillByte);
    return out;
}

std::string makeFakeJpeg(size_t totalBytes, char fillByte = 'J') {
    std::string out;
    out.reserve(std::max<size_t>(totalBytes, 16U));
    const unsigned char sig[4] = {0xFFU, 0xD8U, 0xFFU, 0xE0U};
    out.append(reinterpret_cast<const char*>(sig), 4U);
    if (totalBytes > out.size()) out.append(totalBytes - out.size(), fillByte);
    return out;
}

std::string makeFakeWebp(size_t totalBytes, char fillByte = 'W') {
    std::string out("RIFF\x24\x00\x00\x00WEBPVP8 ", 16U);
    if (totalBytes > out.size()) out.append(totalBytes - out.size(), fillByte);
    return out;
}

void writeFile(const std::filesystem::path& path, std::string_view content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void testSecurityInvariants(const std::filesystem::path& tmpRoot) {
    TEST("LibraryIndexService rejects path traversal, sibling prefix escape, symlink escape, "
         "directories, >4 MiB files, and non-image magic bytes");
    const std::filesystem::path trustedRoot = tmpRoot / "trusted";
    const std::filesystem::path siblingRoot = tmpRoot / "trusted2";
    const std::filesystem::path outsideDir = tmpRoot / "outside";
    std::filesystem::create_directories(trustedRoot);
    std::filesystem::create_directories(siblingRoot);
    std::filesystem::create_directories(outsideDir);

    const std::filesystem::path validPng = trustedRoot / "good.png";
    const std::filesystem::path validJpegNoExt = trustedRoot / "abcdef0123456789";
    const std::filesystem::path validWebp = trustedRoot / "banner.webp";
    const std::filesystem::path outsidePng = outsideDir / "secret.png";
    const std::filesystem::path siblingPng = siblingRoot / "sibling.png";
    const std::filesystem::path bogusPng = trustedRoot / "fake.png";
    const std::filesystem::path oversizedPng = trustedRoot / "huge.png";
    const std::filesystem::path symlinkEscape = trustedRoot / "escape.png";

    writeFile(validPng, makeFakePng(64));
    writeFile(validJpegNoExt, makeFakeJpeg(64));
    writeFile(validWebp, makeFakeWebp(64));
    writeFile(outsidePng, makeFakePng(64));
    writeFile(siblingPng, makeFakePng(64));
    writeFile(bogusPng, "<html><body>not a png</body></html>");
    writeFile(oversizedPng, makeFakePng(MAX_ART_FILE_BYTES + 1U));
    std::error_code ec;
    std::filesystem::create_symlink(outsidePng, symlinkEscape, ec);
#ifndef _WIN32
    EXPECT(!ec);
#endif

    // Valid files pass with sniffed Content-Type regardless of extension.
    const auto okPng =
        validateArtCandidate(ArtCandidate{validPng, trustedRoot, {}, {}}, AppArtVariant::Capsule);
    EXPECT(okPng.has_value());
    if (okPng) EXPECT_EQ(okPng->contentType, std::string("image/png"));

    const auto okJpeg = validateArtCandidate(ArtCandidate{validJpegNoExt, trustedRoot, {}, {}},
                                             AppArtVariant::Capsule);
    EXPECT(okJpeg.has_value());
    if (okJpeg) EXPECT_EQ(okJpeg->contentType, std::string("image/jpeg"));

    const auto okWebp =
        validateArtCandidate(ArtCandidate{validWebp, trustedRoot, {}, {}}, AppArtVariant::Hero);
    EXPECT(okWebp.has_value());
    if (okWebp) EXPECT_EQ(okWebp->contentType, std::string("image/webp"));

    // Attacks & violations MUST be rejected:
    EXPECT(!validateArtCandidate(
                ArtCandidate{trustedRoot / ".." / "outside" / "secret.png", trustedRoot, {}, {}},
                AppArtVariant::Capsule)
                .has_value());
    EXPECT(
        !validateArtCandidate(ArtCandidate{siblingPng, trustedRoot, {}, {}}, AppArtVariant::Capsule)
             .has_value());
    if (!ec) {
        EXPECT(!validateArtCandidate(ArtCandidate{symlinkEscape, trustedRoot, {}, {}},
                                     AppArtVariant::Capsule)
                    .has_value());
    }
    EXPECT(!validateArtCandidate(ArtCandidate{trustedRoot, trustedRoot, {}, {}},
                                 AppArtVariant::Capsule)
                .has_value());
    EXPECT(!validateArtCandidate(ArtCandidate{oversizedPng, trustedRoot, {}, {}},
                                 AppArtVariant::Capsule)
                .has_value());
    EXPECT(
        !validateArtCandidate(ArtCandidate{bogusPng, trustedRoot, {}, {}}, AppArtVariant::Capsule)
             .has_value());

    // Direct isCanonicalPathWithinRoot() hardening: rejects ".." anywhere in the suffix even if
    // called without weakly_canonical(), and rejects "." referring to the root itself.
    EXPECT(!isCanonicalPathWithinRoot(trustedRoot / "sub" / ".." / ".." / "outside" / "secret.png",
                                      trustedRoot));
    EXPECT(!isCanonicalPathWithinRoot(trustedRoot / ".", trustedRoot));
    EXPECT(isCanonicalPathWithinRoot(trustedRoot / "sub" / "good.png", trustedRoot));

    // Inline bytes also enforce <= 4 MiB and magic-byte sniffing.
    EXPECT(!validateArtCandidate(ArtCandidate{{}, {}, "not-image-bytes", {}}, AppArtVariant::Icon)
                .has_value());
    EXPECT(validateArtCandidate(ArtCandidate{{}, {}, makeFakePng(64), {}}, AppArtVariant::Icon)
               .has_value());

    TEST("Steam shortcut icons & Heroic sideload art reject arbitrary paths outside explicit "
         "trusted roots (zero parent_path bypass)");
    const std::filesystem::path appDir = tmpRoot / "game_install";
    const std::filesystem::path appIcon = appDir / "game_icon.png";
    const std::filesystem::path appCover = appDir / "cover.png";
    const std::filesystem::path appExe = appDir / "game.bin";
    writeFile(appIcon, makeFakePng(64));
    writeFile(appCover, makeFakePng(64));
    writeFile(appExe, "binary");

    // Steam shortcut icon pointing outside steamRoot/appDir is rejected; inside appDir passes.
    const auto blockedShortcut = resolveSteamShortcutArtCandidates(0x80000001U, outsidePng.string(),
                                                                   {}, trustedRoot, {appDir});
    EXPECT(!blockedShortcut[appArtVariantIndex(AppArtVariant::Icon)].has_value());
    const auto allowedShortcut =
        resolveSteamShortcutArtCandidates(0x80000001U, appIcon.string(), {}, trustedRoot, {appDir});
    EXPECT(allowedShortcut[appArtVariantIndex(AppArtVariant::Icon)].has_value());
    if (const auto& cand = allowedShortcut[appArtVariantIndex(AppArtVariant::Icon)]) {
        EXPECT(validateArtCandidate(*cand, AppArtVariant::Icon).has_value());
    }

    // Heroic sideload art pointing outside heroicRoot and install dir is rejected; inside appDir
    // passes cleanly.
    const std::filesystem::path heroicSec = tmpRoot / "heroic_sec";
    writeFile(
        heroicSec / "sideload_apps" / "library.json",
        std::string(
            R"({"games":[{"app_name":"bad","title":"Evil Sideload","install":{"executable":")") +
            appExe.generic_string() + R"("},"art_cover":")" + outsidePng.generic_string() +
            R"(","art_square":"\\\\smb\\share\\leak.png"},{"app_name":"good","title":"Good Sideload","install":{"executable":")" +
            appExe.generic_string() + R"("},"art_cover":")" + appCover.generic_string() +
            R"("}]})");
    LauncherScanContext secCtx;
    scanHeroicConfigDirectory(heroicSec, secCtx);
    LibraryIndexService secSvc([&]() {
        LibraryScanResult res;
        res.entries = secCtx.entries;
        return res;
    });
    (void)secSvc.scanNow();
    EXPECT(secSvc.getArt("heroic:bad", AppArtVariant::Capsule).status == ArtLookupStatus::NotFound);
    EXPECT(secSvc.getArt("heroic:bad", AppArtVariant::Hero).status == ArtLookupStatus::NotFound);
    EXPECT(secSvc.getArt("heroic:good", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
}

void testLruCacheEvictionAndEtag304(const std::filesystem::path& tmpRoot) {
    TEST("LibraryIndexService bounded RAM LRU cache evicts LRU entry, serves from RAM, and "
         "returns 304 NotModified on ETag match");
    const std::filesystem::path artRoot = tmpRoot / "lru_art";
    std::filesystem::create_directories(artRoot);
    const std::filesystem::path fA = artRoot / "a.png";
    const std::filesystem::path fB = artRoot / "b.png";
    const std::filesystem::path fC = artRoot / "c.png";
    writeFile(fA, makeFakePng(100, 'A'));
    writeFile(fB, makeFakePng(100, 'B'));
    writeFile(fC, makeFakePng(100, 'C'));

    LibraryIndexService::Config cfg;
    cfg.maxCacheBytes = 220U; // Fits 2 entries (200 B), evicts LRU when 3rd is inserted.
    LibraryIndexService svc(
        [&]() {
            LibraryScanResult res;
            auto makeEntry = [&](std::string id, std::string name, const std::filesystem::path& p) {
                ScannedAppEntry e;
                e.app.id = std::move(id);
                e.app.kind = "game";
                e.app.name = std::move(name);
                e.app.category = "game";
                e.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                    ArtCandidate{p, artRoot, {}, {}};
                return e;
            };
            res.entries.push_back(makeEntry("app:a", "Alpha", fA));
            res.entries.push_back(makeEntry("app:b", "Beta", fB));
            res.entries.push_back(makeEntry("app:c", "Gamma", fC));
            return res;
        },
        cfg);

    (void)svc.scanNow();

    const auto hitA = svc.getArt("app:a", AppArtVariant::Capsule);
    EXPECT(hitA.status == ArtLookupStatus::Found);
    EXPECT(hitA.file.has_value());
    EXPECT_EQ(svc.cacheEntryCount(), size_t{1});
    EXPECT_EQ(svc.cacheBytesUsed(), size_t{100});

    // Conditional GET with matching ETag -> 304 NotModified!
    const auto notMod = svc.getArt("app:a", "cover", hitA.etag);
    EXPECT(notMod.status == ArtLookupStatus::NotModified);
    EXPECT(!notMod.file.has_value());
    EXPECT_EQ(notMod.etag, hitA.etag);

    // Load B (cache = [B, A], 200 B), then touch A (cache = [A, B]).
    EXPECT(svc.getArt("app:b", "capsule").status == ArtLookupStatus::Found);
    EXPECT(svc.getArt("app:a", "cover").status == ArtLookupStatus::Found);
    EXPECT_EQ(svc.cacheEntryCount(), size_t{2});

    // Load C -> must evict B (LRU), keeping [C, A] (200 B <= 220 B)!
    EXPECT(svc.getArt("app:c", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
    EXPECT_EQ(svc.cacheEntryCount(), size_t{2});
    EXPECT(svc.cacheBytesUsed() <= cfg.maxCacheBytes);

    // Delete backing files on disk: A and C MUST still serve from RAM LRU, while evicted B misses!
    std::error_code ec;
    std::filesystem::remove(fA, ec);
    std::filesystem::remove(fB, ec);
    std::filesystem::remove(fC, ec);
    EXPECT(svc.getArt("app:a", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
    EXPECT(svc.getArt("app:c", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
    EXPECT(svc.getArt("app:b", AppArtVariant::Capsule).status == ArtLookupStatus::NotFound);
}

void testAllLauncherScannersAndPriority(const std::filesystem::path& tmpRoot) {
    TEST("End-to-end offline scanners: Steam (custom grid > 2024+ hashed > legacy, localconfig, "
         "shortcuts), Heroic (images-cache SHA-256 + timestamp), Lutris, Epic, GOG, Xbox");
    // 1. Steam sandbox
    const std::filesystem::path steamRoot = tmpRoot / "steam";
    writeFile(steamRoot / "steamapps" / "appmanifest_1091500.acf", R"(
"AppState"
{
    "appid"         "1091500"
    "name"          "Cyberpunk 2077"
    "StateFlags"    "4"
    "installdir"    "Cyberpunk 2077"
    "LastPlayed"    "1735000000"
    "SizeOnDisk"    "74892140544"
}
)");
    writeFile(steamRoot / "userdata" / "12345" / "config" / "localconfig.vdf", R"(
"UserLocalConfigStore"
{
    "Software" { "Valve" { "Steam" { "apps" {
        "1091500" { "Playtime" "4120" "LastPlayed" "1735241200" }
    }}}}
}
)");
    const std::string sha1 = "abcdef0123456789abcdef0123456789abcdef01";
    // Custom grid overrides cover (PNG), hashed subfolder provides hero (JPEG) & logo (PNG),
    // legacy flat provides icon (JPEG).
    writeFile(steamRoot / "userdata" / "12345" / "config" / "grid" / "1091500p.png",
              makeFakePng(80, 'G'));
    writeFile(steamRoot / "appcache" / "librarycache" / "1091500" / sha1 / "library_capsule.jpg",
              makeFakeJpeg(80, 'H'));
    writeFile(steamRoot / "appcache" / "librarycache" / "1091500" / sha1 / "library_hero_2x.jpg",
              makeFakeJpeg(90, 'B'));
    writeFile(steamRoot / "appcache" / "librarycache" / "1091500" / sha1 / "logo.png",
              makeFakePng(70, 'L'));
    writeFile(steamRoot / "appcache" / "librarycache" / "1091500_icon.jpg", makeFakeJpeg(50, 'I'));

    // 2. Heroic sandbox with extensionless images-cache/<sha256>
    const std::filesystem::path heroicRoot = tmpRoot / "heroic";
    const std::string coverUrl = "https://cdn.example.invalid/heroic-cover.jpg";
    writeFile(
        heroicRoot / "legendaryConfig" / "legendary" / "installed.json",
        R"({"Sugar":{"app_name":"Sugar","title":"Rocket League","install_path":"/games/rl","install_size":25000000000}})");
    writeFile(
        heroicRoot / "store_cache" / "legendary_library.json",
        std::string(R"({"library":[{"app_name":"Sugar","title":"Rocket League","art_square":")") +
            coverUrl +
            R"(","extra":{"releaseDate":"2015-07-07","about":{"genres":["Sports"]}}}]})");
    writeFile(heroicRoot / "store" / "timestamp.json",
              R"({"Sugar":{"lastPlayed":"2025-12-26T10:00:00Z","totalPlayed":310}})");
    writeFile(heroicRoot / "images-cache" / heroicImageCacheFilename(coverUrl), makeFakeWebp(64));

    // 3. Lutris YAML + cache
    const std::filesystem::path lutrisCfg = tmpRoot / "lutris_cfg";
    const std::filesystem::path lutrisCache = tmpRoot / "lutris_cache";
    writeFile(lutrisCfg / "celeste-1700000000.yml",
              "name: Celeste\nrunner: linux\nyear: 2018\ngame:\n  working_dir: /games/celeste\n");
    writeFile(lutrisCache / "coverart" / "celeste.jpg", makeFakeJpeg(64));
    writeFile(lutrisCache / "banners" / "celeste.png", makeFakePng(64));

    // 4. Epic + GOG + Xbox
    const std::filesystem::path epicDir = tmpRoot / "epic";
    writeFile(
        epicDir / "aw2.item",
        R"({"AppName":"AW2","DisplayName":"Alan Wake 2","InstallLocation":"/epic/aw2","LaunchExecutable":"aw2.exe","CatalogNamespace":"ns","CatalogItemId":"cid","InstallSize":90000,"bIsIncompleteInstall":false,"AppCategories":["games"]})");
    const std::filesystem::path gogDir = tmpRoot / "gog_game";
    const std::filesystem::path gogWeb = tmpRoot / "gog_webcache";
    writeFile(
        gogDir / "goggame-123.info",
        R"({"gameId":"123","name":"Witcher 3","playTasks":[{"type":"FileTask","isPrimary":true,"path":"w3.exe"}]})");
    writeFile(gogWeb / "user1" / "gog_123" / "vertical_cover.jpg", makeFakeJpeg(64));
    const std::filesystem::path xboxDir = tmpRoot / "xbox_pkg";
    writeFile(
        xboxDir / "MicrosoftGame.config",
        R"(<Game><ExecutableList><Executable Name="fh5.exe" Id="Game"/></ExecutableList><ShellVisuals DefaultDisplayName="Forza Horizon 5" Square480x480Logo="Assets\cover.png" SplashScreenImage="Assets\hero.png" StoreLogo="Assets\icon.png"/></Game>)");
    writeFile(xboxDir / "Assets" / "cover.png", makeFakePng(64));
    writeFile(xboxDir / "Assets" / "hero.png", makeFakePng(64));
    writeFile(xboxDir / "Assets" / "icon.png", makeFakePng(64));

    // 5. Playnite 8 JSON fallback + files/<guid>/ cover (with remote URL blocked)
    const std::filesystem::path playnite8Root = tmpRoot / "playnite8";
    writeFile(
        playnite8Root / "games" / "p8-guid.json",
        R"({"Id":"p8-guid","Name":"Hollow Knight","IsInstalled":true,"Playtime":6000,"ReleaseYear":2017,"CoverImage":"p8-guid/cover.jpg","BackgroundImage":"https://cdn.example/remote.jpg"})");
    writeFile(playnite8Root / "files" / "p8-guid" / "cover.jpg", makeFakeJpeg(64));

    LibraryIndexService svc([&]() {
        LauncherScanContext ctx;
        scanSteamRootDirectory(steamRoot, ctx);
        scanHeroicConfigDirectory(heroicRoot, ctx);
        scanLutrisDirectories(lutrisCfg, lutrisCache, {}, ctx);
        scanEpicManifestsDirectory(epicDir, ctx);
        scanGogInstallDirectory(gogDir, gogWeb, ctx);
        scanXboxPackageRoot(xboxDir, "Microsoft.Forza_8wekyb3d8bbwe", ctx);
        scanPlayniteDatabaseDirectory(playnite8Root, ctx);
        LibraryScanResult res;
        res.entries = std::move(ctx.entries);
        return res;
    });

    const auto snap = svc.scanNow();
    EXPECT_EQ(snap->apps.size(), size_t{7});
    EXPECT(svc.getArt("playnite:p8-guid", "cover").status == ArtLookupStatus::Found);
    // Default hero falls back to cover (remote-only BackgroundImage is never fetched); strict
    // hero and strict-only logo return NotFound cleanly.
    const auto playniteHero = svc.getArt("playnite:p8-guid", "hero");
    EXPECT(playniteHero.status == ArtLookupStatus::Found);
    EXPECT(playniteHero.resolvedVariant == AppArtVariant::Cover);
    EXPECT(
        svc.getArt("playnite:p8-guid", AppArtVariant::Hero, "", /*allowFallback=*/false).status ==
        ArtLookupStatus::NotFound);
    EXPECT(svc.getArt("playnite:p8-guid", "logo").status == ArtLookupStatus::NotFound);

    // Verify Steam custom grid override won (PNG instead of hashed JPEG), plus hashed hero & logo!
    const auto steamCover = svc.getArt("steam:1091500", AppArtVariant::Capsule);
    EXPECT(steamCover.status == ArtLookupStatus::Found);
    if (steamCover.file) EXPECT_EQ(steamCover.file->contentType, std::string("image/png"));
    const auto steamHero = svc.getArt("steam:1091500", AppArtVariant::Hero);
    EXPECT(steamHero.status == ArtLookupStatus::Found);
    if (steamHero.file) EXPECT_EQ(steamHero.file->contentType, std::string("image/jpeg"));
    const auto steamLogo = svc.getArt("steam:1091500", AppArtVariant::Logo);
    EXPECT(steamLogo.status == ArtLookupStatus::Found);
    if (steamLogo.file) EXPECT_EQ(steamLogo.file->contentType, std::string("image/png"));
    const auto steamIcon = svc.getArt("steam:1091500", AppArtVariant::Icon);
    EXPECT(steamIcon.status == ArtLookupStatus::Found);

    // Verify Heroic extensionless SHA-256 WebP cache sniffed cleanly + metadata populated!
    const auto heroicCover = svc.getArt("heroic:Sugar", "cover");
    EXPECT(heroicCover.status == ArtLookupStatus::Found);
    if (heroicCover.file) EXPECT_EQ(heroicCover.file->contentType, std::string("image/webp"));

    // Verify Lutris, GOG, Xbox art resolved cleanly!
    EXPECT(svc.getArt("lutris:celeste", "cover").status == ArtLookupStatus::Found);
    EXPECT(svc.getArt("lutris:celeste", "hero").status == ArtLookupStatus::Found);
    EXPECT(svc.getArt("gog:123", "cover").status == ArtLookupStatus::Found);
    EXPECT(svc.getArt("xbox:Microsoft.Forza_8wekyb3d8bbwe", "cover").status ==
           ArtLookupStatus::Found);
    EXPECT(svc.getArt("xbox:Microsoft.Forza_8wekyb3d8bbwe", "hero").status ==
           ArtLookupStatus::Found);
    EXPECT(svc.getArt("xbox:Microsoft.Forza_8wekyb3d8bbwe", "icon").status ==
           ArtLookupStatus::Found);

    // Verify deterministic sorting: Cyberpunk 2077 (lastPlayed 1735241200) or Heroic Sugar
    // (2025-12-26 -> ~1766743200) comes first!
    EXPECT_EQ(snap->apps[0].id, std::string("heroic:Sugar"));
    EXPECT_EQ(snap->apps[0].playtimeMinutes, uint32_t{310});
    EXPECT_EQ(snap->apps[1].id, std::string("steam:1091500"));
    EXPECT_EQ(snap->apps[1].playtimeMinutes, uint32_t{4120});
    EXPECT_EQ(snap->apps[1].sizeOnDiskBytes, uint64_t{74892140544});
}

void testDebouncedBackgroundAndConcurrentReads(const std::filesystem::path& tmpRoot) {
    TEST("Debounced background scan and concurrent multi-thread getArt() reads are race-free");
    const std::filesystem::path dir = tmpRoot / "concurrent";
    std::filesystem::create_directories(dir);
    const std::filesystem::path cover = dir / "cover.png";
    writeFile(cover, makeFakePng(256, 'Z'));

    std::atomic<int> scans{0};
    std::atomic<uint64_t> lastNotifiedVer{0};
    LibraryIndexService::Config cfg;
    cfg.scanDebounce = std::chrono::milliseconds(60);
    cfg.onSnapshotUpdated = [&](uint64_t v) {
        lastNotifiedVer.store(v, std::memory_order_release);
    };

    LibraryIndexService svc(
        [&]() {
            scans.fetch_add(1, std::memory_order_relaxed);
            LibraryScanResult res;
            ScannedAppEntry e;
            e.app.id = "steam:42";
            e.app.kind = "game";
            e.app.name = "Concurrent Quest";
            e.app.category = "game";
            e.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                ArtCandidate{cover, dir, {}, {}};
            res.entries.push_back(std::move(e));
            return res;
        },
        cfg);

    svc.start();
    // Rapid burst of debounced refresh requests coalesces into a single scan!
    for (int i = 0; i < 10; ++i) svc.requestRefresh(/*immediate=*/false);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (lastNotifiedVer.load(std::memory_order_acquire) == 0U &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT(lastNotifiedVer.load(std::memory_order_acquire) >= 1U);
    EXPECT(scans.load(std::memory_order_relaxed) <= 2);

    // Hammer concurrent getArt() across 8 threads while triggering refreshes!
    std::atomic<bool> failed{false};
    std::vector<std::thread> readers;
    readers.reserve(8U);
    for (int t = 0; t < 8; ++t) {
        readers.emplace_back([&]() {
            for (int iter = 0; iter < 50; ++iter) {
                const auto res = svc.getArt("steam:42", AppArtVariant::Capsule);
                if (res.status != ArtLookupStatus::Found || !res.file ||
                    res.file->contentType != "image/png" || res.file->bytes.size() != 256U) {
                    failed.store(true, std::memory_order_release);
                    break;
                }
            }
        });
    }
    for (int i = 0; i < 4; ++i) (void)svc.scanNow();
    for (auto& th : readers) th.join();
    svc.stop();
    EXPECT(!failed.load(std::memory_order_acquire));
}

void testNonAsciiUtf8Paths(const std::filesystem::path& tmpRoot) {
    TEST("SAT-13: offline scanners and art loader handle non-ASCII UTF-8 paths (Latin, CJK, "
         "Cyrillic) without relying on a Windows UTF-8 process code page");
    // UTF-8: "José-日本-Игры" — no single Windows ANSI code page can encode all three scripts.
    const std::string utf8Tag =
        "Jos\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC-\xD0\x98\xD0\xB3\xD1\x80\xD1\x8B";
    const std::filesystem::path base = tmpRoot / pathFromUtf8(utf8Tag);

    // 1. Steam root + secondary UTF-8 library via libraryfolders.vdf + UTF-8 shortcut exe/icon.
    const std::filesystem::path steamRoot =
        base / pathFromUtf8("Steam-\xD0\x9F\xD0\xB0\xD0\xBF\xD0\xBA\xD0\xB0");
    const std::filesystem::path extraLib =
        base / pathFromUtf8("\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0Lib");
    const std::string extraLibUtf8 = utf8FromPath(extraLib);
    auto escapeForVdf = [](std::string_view s) {
        std::string out;
        for (char c : s) {
            if (c == '\\' || c == '"') out.push_back('\\');
            out.push_back(c);
        }
        return out;
    };
    writeFile(steamRoot / "steamapps" / "libraryfolders.vdf",
              "\"libraryfolders\"\n{\n  \"0\" { \"path\" \"" + escapeForVdf(extraLibUtf8) +
                  "\" }\n}\n");
    const std::string steamGameDirName =
        "\xE9\xAD\x94\xE6\xB3\x95-\xD0\x98\xD0\xB3\xD1\x80\xD0\xB0";
    writeFile(extraLib / "steamapps" / "appmanifest_4242.acf",
              "\"AppState\"\n{\n  \"appid\" \"4242\"\n  \"name\" \"UTF8 Quest\"\n"
              "  \"StateFlags\" \"4\"\n  \"installdir\" \"" +
                  steamGameDirName + "\"\n}\n");
    std::filesystem::create_directories(extraLib / "steamapps" / "common" /
                                        pathFromUtf8(steamGameDirName));
    writeFile(steamRoot / "userdata" / "77" / "config" / "grid" / "4242p.png", makeFakePng(64));

    const std::filesystem::path scDir = base / pathFromUtf8("Shortcut-\xE6\x97\xA5\xE6\x9C\xAC");
    const std::filesystem::path scExe =
        scDir / pathFromUtf8("launch-\xD0\xA2\xD0\xB5\xD1\x81\xD1\x82.exe");
    const std::filesystem::path scIcon = scDir / pathFromUtf8("icon-\xC3\xA9.png");
    writeFile(scExe, "MZ");
    writeFile(scIcon, makeFakePng(64));
    // Build minimal binary shortcuts.vdf with 1 entry referencing scExe, scDir, and scIcon.
    std::string scVdf;
    auto pushStr = [&](std::string_view key, std::string_view val) {
        scVdf.push_back('\x01');
        scVdf.append(key);
        scVdf.push_back('\0');
        scVdf.append(val);
        scVdf.push_back('\0');
    };
    scVdf.push_back('\x00');
    scVdf.append("shortcuts");
    scVdf.push_back('\0');
    scVdf.push_back('\x00');
    scVdf.append("0");
    scVdf.push_back('\0');
    scVdf.push_back('\x02');
    scVdf.append("appid");
    scVdf.push_back('\0');
    const uint32_t scAppId = 0x80001234U;
    scVdf.append(reinterpret_cast<const char*>(&scAppId), sizeof(scAppId));
    pushStr("AppName", "Shortcut UTF8");
    pushStr("Exe", "\"" + utf8FromPath(scExe) + "\"");
    pushStr("StartDir", "\"" + utf8FromPath(scDir) + "\"");
    pushStr("icon", utf8FromPath(scIcon));
    scVdf.push_back('\x08');
    scVdf.push_back('\x08');
    scVdf.push_back('\x08');
    writeFile(steamRoot / "userdata" / "77" / "config" / "shortcuts.vdf", scVdf);

    // 2. Heroic sideload with UTF-8 executable & cover art.
    const std::filesystem::path heroicRoot = base / pathFromUtf8("Heroic-\xD0\x94\xD0\xBE\xD0\xBC");
    const std::filesystem::path sideDir = base / pathFromUtf8("Sideload-\xE6\x97\xA5");
    const std::filesystem::path sideExe = sideDir / "game.exe";
    const std::filesystem::path sideArt = sideDir / pathFromUtf8("cover-\xD0\x90.png");
    writeFile(sideExe, "MZ");
    writeFile(sideArt, makeFakePng(64));
    writeFile(heroicRoot / "sideload_apps" / "library.json",
              "{\"games\":[{\"app_name\":\"side1\",\"title\":\"Side UTF8\",\"is_installed\":true,"
              "\"folder_name\":\"" +
                  escapeForVdf(utf8FromPath(sideDir)) + "\",\"install\":{\"executable\":\"" +
                  escapeForVdf(utf8FromPath(sideExe)) + "\"},\"art_cover\":\"" +
                  escapeForVdf(utf8FromPath(sideArt)) + "\"}]}");

    // 3. Epic manifest with UTF-8 install location & relative launch executable.
    const std::filesystem::path epicDir = base / "epic";
    const std::filesystem::path epicInstall =
        base / pathFromUtf8("Epic-\xD0\x98\xD0\xB3\xD1\x80\xD0\xB0");
    const std::string epicRelExe = "bin/play-\xC3\xA9.exe";
    writeFile(epicInstall / pathFromUtf8(epicRelExe), "MZ");
    writeFile(
        epicDir / "u8.item",
        "{\"AppName\":\"U8Epic\",\"DisplayName\":\"Epic UTF8\",\"InstallLocation\":\"" +
            escapeForVdf(utf8FromPath(epicInstall)) + "\",\"LaunchExecutable\":\"" + epicRelExe +
            "\",\"CatalogNamespace\":\"ns\",\"CatalogItemId\":\"cid\","
            "\"InstallSize\":100,\"bIsIncompleteInstall\":false,\"AppCategories\":[\"games\"]}");

    // 4. GOG install + webcache under UTF-8 directories.
    const std::filesystem::path gogDir = base / pathFromUtf8("GOG-\xE6\x97\xA5\xE6\x9C\xAC");
    const std::filesystem::path gogWeb = base / pathFromUtf8("GOGWeb-\xD0\x9A\xD1\x8D\xD1\x88");
    writeFile(gogDir / "goggame-777.info",
              "{\"gameId\":\"777\",\"name\":\"GOG UTF8\",\"playTasks\":[{\"type\":\"FileTask\","
              "\"isPrimary\":true,\"path\":\"run-\xC3\xA9.exe\"}]}");
    writeFile(gogDir / pathFromUtf8("run-\xC3\xA9.exe"), "MZ");
    writeFile(gogWeb / "u1" / "gog_777" / "vertical_cover.jpg", makeFakeJpeg(64));

    // 5. Xbox GDK package under UTF-8 directory with UTF-8 asset filename.
    const std::filesystem::path xboxDir = base / pathFromUtf8("Xbox-\xD0\x9F\xD0\xB0\xD0\xBA");
    writeFile(xboxDir / "MicrosoftGame.config",
              "<Game><ExecutableList><Executable Name=\"x.exe\" Id=\"App\"/></ExecutableList>"
              "<ShellVisuals DefaultDisplayName=\"Xbox UTF8\" "
              "Square480x480Logo=\"Assets\\logo-\xE6\x97\xA5.png\"/></Game>");
    writeFile(xboxDir / "Assets" / pathFromUtf8("logo-\xE6\x97\xA5.png"), makeFakePng(64));

    LauncherScanContext capturedCtx;
    LibraryIndexService svc([&]() {
        LauncherScanContext ctx;
        scanSteamRootDirectory(steamRoot, ctx);
        scanHeroicConfigDirectory(heroicRoot, ctx);
        scanEpicManifestsDirectory(epicDir, ctx);
        scanGogInstallDirectory(gogDir, gogWeb, ctx);
        scanXboxPackageRoot(xboxDir, "Contoso.Utf8Game_8wekyb3d8bbwe", ctx);
        capturedCtx.installDirs = ctx.installDirs;
        capturedCtx.launchExes = ctx.launchExes;
        LibraryScanResult res;
        res.entries = std::move(ctx.entries);
        return res;
    });

    const auto snap = svc.scanNow();
    EXPECT_EQ(snap->apps.size(), size_t{6});
    EXPECT(svc.getArt("steam:4242", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
    EXPECT(std::filesystem::is_directory(pathFromUtf8(capturedCtx.installDirs["steam:4242"])));

    // Verify shortcut icon & install dir round-trip cleanly through UTF-8.
    std::string shortcutId;
    for (const FoundApp& app : snap->apps) {
        if (app.name == "Shortcut UTF8") shortcutId = app.id;
    }
    EXPECT(!shortcutId.empty());
    EXPECT(svc.getArt(shortcutId, AppArtVariant::Icon).status == ArtLookupStatus::Found);
    EXPECT(std::filesystem::is_directory(pathFromUtf8(capturedCtx.installDirs[shortcutId])));

    EXPECT(svc.getArt("heroic:side1", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
    EXPECT(std::filesystem::is_regular_file(pathFromUtf8(capturedCtx.launchExes["epic:U8Epic"])));
    EXPECT(svc.getArt("gog:777", AppArtVariant::Capsule).status == ArtLookupStatus::Found);
    EXPECT(std::filesystem::is_regular_file(pathFromUtf8(capturedCtx.launchExes["gog:777"])));
    EXPECT(svc.getArt("xbox:Contoso.Utf8Game_8wekyb3d8bbwe", AppArtVariant::Capsule).status ==
           ArtLookupStatus::Found);
    EXPECT(std::filesystem::is_directory(
        pathFromUtf8(capturedCtx.installDirs["xbox:Contoso.Utf8Game_8wekyb3d8bbwe"])));
}

} // namespace

int main() {
    satellite::setSha256Provider(&satellite::net::sha256Chunks);
    return satellite::test::runMain("test_library_index", [] {
#ifdef _WIN32
        const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto tmpRoot =
            std::filesystem::temp_directory_path() /
            ("satellite_test_library_index_" + std::to_string(pid) + "_" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::remove_all(tmpRoot, ec);
        std::filesystem::create_directories(tmpRoot, ec);
        EXPECT(!ec);

        testSecurityInvariants(tmpRoot);
        testLruCacheEvictionAndEtag304(tmpRoot);
        testAllLauncherScannersAndPriority(tmpRoot);
        testNonAsciiUtf8Paths(tmpRoot);
        testDebouncedBackgroundAndConcurrentReads(tmpRoot);

#ifdef SATELLITE_LOCK_STATS
        {
            TEST("library.cache obeys leaf lock law (zero nesting, zero blocking holds, zero "
                 "overflows)");
            const lockstats::Snapshot snap = lockstats::snapshot();
            EXPECT_EQ(snap.overflows, uint64_t{0});
            const lockstats::LockStats* libLock = snap.find("library.cache");
            EXPECT(libLock != nullptr);
            if (libLock != nullptr) {
                EXPECT(libLock->role(ThreadRole::Background).acquisitions > 0U);
            }
            for (const lockstats::NamePair& edge : snap.edges) {
                EXPECT(edge.first != "library.cache" && edge.second != "library.cache");
            }
            for (const lockstats::NamePair& block : snap.blocking) {
                EXPECT(block.second != "library.cache");
            }
        }
#endif

        satellite::test::removeTestDir(tmpRoot);
    });
}
