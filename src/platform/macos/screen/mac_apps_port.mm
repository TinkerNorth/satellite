// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_apps_port.h"

#include "core/screen/app_close_policy.h"
#include "core/screen/library_index.h"
#include "core/screen/steam_vdf.h"
#include "core/types.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <libproc.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace satellite::screen {

namespace {

constexpr int64_t ERR_APP_NOT_FOUND = -10814; // kLSApplicationNotFoundErr
constexpr int64_t LAUNCH_WAIT_SECONDS = 5;
constexpr int64_t MAC_STEAM_CLOSE_WAIT_MS = 2000;
constexpr int64_t MAC_GRACEFUL_CHECK_MS = 200;
constexpr int64_t MAC_FORCE_TERMINATE_GRACE_MS = 400;
constexpr int64_t MAC_FORCE_WAIT_MS = 1000;
constexpr int64_t MAC_SIGKILL_WAIT_MS = 500;
constexpr int64_t MAC_POLL_STEP_MS = 50;
constexpr int64_t MAC_FAST_POLL_WINDOW_NS = 10LL * NSEC_PER_SEC;
constexpr uint64_t MAC_FAST_POLL_INTERVAL_NS = 200ULL * NSEC_PER_MSEC;

struct ManagedApp {
    std::string id;
    std::string kind;
    std::string name;
    std::string bundlePath;
    std::string bundleId;
    bool isSteam = false;
};

std::string devAppsFromEnvironment() {
    const char* const raw = std::getenv("SATELLITE_SCREEN_DEV_APPS");
    return raw == nullptr ? std::string() : std::string(raw);
}

std::string trimWhitespace(std::string_view input) {
    size_t start = 0U;
    while (start < input.size() && std::isspace(static_cast<unsigned char>(input[start])) != 0) {
        ++start;
    }
    size_t end = input.size();
    while (end > start && std::isspace(static_cast<unsigned char>(input[end - 1U])) != 0) { --end; }
    return std::string(input.substr(start, end - start));
}

std::string nsToStd(NSString* value) {
    if (value == nil) return {};
    const char* const utf8 = [value UTF8String];
    return utf8 == nullptr ? std::string() : std::string(utf8);
}

NSString* stdToNs(const std::string& value) {
    return [NSString stringWithUTF8String:value.c_str()];
}

std::optional<std::string> findSteamBundlePath() {
    @autoreleasepool {
        NSFileManager* const fm = [NSFileManager defaultManager];
        NSArray<NSString*>* const candidates = @[
            @"/Applications/Steam.app",
            [NSHomeDirectory() stringByAppendingPathComponent:@"Applications/Steam.app"],
        ];
        for (NSString* path in candidates) {
            BOOL isDir = NO;
            if ([fm fileExistsAtPath:path isDirectory:&isDir] != NO && isDir != NO) {
                return nsToStd(path);
            }
        }
        NSURL* const found = [[NSWorkspace sharedWorkspace]
            URLForApplicationWithBundleIdentifier:stdToNs(std::string(STEAM_BUNDLE_ID))];
        if (found != nil && found.path != nil) {
            BOOL isDir = NO;
            if ([fm fileExistsAtPath:found.path isDirectory:&isDir] != NO && isDir != NO) {
                return nsToStd(found.path);
            }
        }
        return std::nullopt;
    }
}

std::optional<ManagedApp> inspectDevBundle(const std::string& path, size_t index) {
    @autoreleasepool {
        NSString* const nsPath = stdToNs(path);
        NSFileManager* const fm = [NSFileManager defaultManager];
        BOOL isDir = NO;
        if ([fm fileExistsAtPath:nsPath isDirectory:&isDir] == NO || isDir == NO) {
            return std::nullopt;
        }
        NSBundle* const bundle = [NSBundle bundleWithPath:nsPath];
        if (bundle == nil) return std::nullopt;

        const std::string bundleId = nsToStd([bundle bundleIdentifier]);
        NSString* displayName = [bundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
        if (![displayName isKindOfClass:[NSString class]] || [displayName length] == 0U) {
            displayName = [bundle objectForInfoDictionaryKey:@"CFBundleName"];
        }
        std::string name =
            [displayName isKindOfClass:[NSString class]] ? nsToStd(displayName) : std::string();
        if (name.empty()) {
            name = nsToStd([[nsPath lastPathComponent] stringByDeletingPathExtension]);
        }
        if (name.empty()) name = "App";

        ManagedApp app;
        app.id = makeDevAppId(bundleId, name, index);
        app.kind = "dev";
        app.name = std::move(name);
        app.bundlePath = nsToStd([nsPath stringByStandardizingPath]);
        app.bundleId = bundleId;
        app.isSteam = false;
        return app;
    }
}

NSRunningApplication* findRunningApp(const ManagedApp& app) {
    @autoreleasepool {
        if (!app.bundleId.empty()) {
            NSArray<NSRunningApplication*>* const matches = [NSRunningApplication
                runningApplicationsWithBundleIdentifier:stdToNs(app.bundleId)];
            for (NSRunningApplication* running in matches) {
                if (running.terminated == NO) return running;
            }
        }
        NSArray<NSRunningApplication*>* const all =
            [[NSWorkspace sharedWorkspace] runningApplications];
        for (NSRunningApplication* running in all) {
            if (running.terminated != NO || running.bundleURL == nil) continue;
            const std::string runningPath =
                nsToStd([running.bundleURL.path stringByStandardizingPath]);
            if (runningPath == app.bundlePath) return running;
        }
        return nil;
    }
}

std::vector<int32_t> collectSteamPids(const ManagedApp& steamApp) {
    std::vector<int32_t> pids;
    @autoreleasepool {
        NSArray<NSRunningApplication*>* const all =
            [[NSWorkspace sharedWorkspace] runningApplications];
        for (NSRunningApplication* running in all) {
            if (running.terminated != NO || running.processIdentifier <= 0) continue;
            const std::string bid = nsToStd(running.bundleIdentifier);
            const std::string bpath =
                running.bundleURL != nil
                    ? nsToStd([running.bundleURL.path stringByStandardizingPath])
                    : std::string();
            const bool byBundle = !bid.empty() && bid.starts_with(STEAM_BUNDLE_ID);
            const bool byPath =
                !steamApp.bundlePath.empty() && !bpath.empty() &&
                (bpath == steamApp.bundlePath || bpath.starts_with(steamApp.bundlePath + "/"));
            if (byBundle || byPath) {
                pids.push_back(static_cast<int32_t>(running.processIdentifier));
            }
        }
    }
    return pids;
}

bool isSteamBigPictureRunningMac(const ManagedApp& steamApp, NSRunningApplication* steamRunning) {
    if (steamRunning == nil || steamRunning.terminated != NO) return false;
    @autoreleasepool {
        const std::vector<int32_t> steamPids = collectSteamPids(steamApp);
        CFArrayRef const rawList = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
        if (rawList == nullptr) { return isMacSteamBigPictureRunning(true, false, {}, steamPids); }
        NSArray* const nsList = CFBridgingRelease(rawList);

        // Find the primary/largest screen dimensions for bounds-based matching when
        // kCGWindowName is withheld prior to Screen Recording permission.
        double displayW = 0.0;
        double displayH = 0.0;
        for (NSScreen* screen in [NSScreen screens]) {
            const NSRect frame = [screen frame];
            if (frame.size.width * frame.size.height > displayW * displayH) {
                displayW = frame.size.width;
                displayH = frame.size.height;
            }
        }

        std::vector<MacWindowInfo> windows;
        windows.reserve([nsList count]);
        for (NSDictionary* entry in nsList) {
            if (![entry isKindOfClass:[NSDictionary class]]) continue;
            NSNumber* const ownerPidNum = entry[(id)kCGWindowOwnerPID];
            NSNumber* const layerNum = entry[(id)kCGWindowLayer];
            NSNumber* const onScreenNum = entry[(id)kCGWindowIsOnscreen];
            NSString* const ownerNameNs = entry[(id)kCGWindowOwnerName];
            NSString* const titleNs = entry[(id)kCGWindowName];
            NSDictionary* const boundsDict = entry[(id)kCGWindowBounds];

            CGRect bounds = CGRectZero;
            if ([boundsDict isKindOfClass:[NSDictionary class]]) {
                if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict,
                                                            &bounds)) {
                    bounds = CGRectZero;
                }
            }

            MacWindowInfo win;
            win.ownerPid = ownerPidNum != nil ? [ownerPidNum intValue] : 0;
            win.ownerName =
                [ownerNameNs isKindOfClass:[NSString class]] ? nsToStd(ownerNameNs) : std::string();
            win.title = [titleNs isKindOfClass:[NSString class]] ? nsToStd(titleNs) : std::string();
            win.layer = layerNum != nil ? [layerNum intValue] : 0;
            win.onScreen = onScreenNum == nil ? true : ([onScreenNum boolValue] != NO);
            win.width = bounds.size.width;
            win.height = bounds.size.height;
            win.displayWidth = displayW;
            win.displayHeight = displayH;
            windows.push_back(std::move(win));
        }
        return isMacSteamBigPictureRunning(true, true, windows, steamPids);
    }
}

struct VerifiedMacTarget {
    pid_t pid = 0;
    NSDate* launchDate = nil;
    std::string bundleId;
    std::string processName;
};

bool isRunningAppSafeToClose(NSRunningApplication* running) {
    if (running == nil || running.terminated != NO) return false;
    const pid_t pid = running.processIdentifier;
    const std::string bid = nsToStd(running.bundleIdentifier);
    const std::string name = running.executableURL != nil
                                 ? nsToStd(running.executableURL.lastPathComponent)
                                 : nsToStd(running.localizedName);
    return isProcessKillSafe(static_cast<int64_t>(pid), static_cast<int64_t>(::getpid()), name,
                             bid);
}

NSRunningApplication* reverifyRunningTarget(const VerifiedMacTarget& target) {
    if (target.pid <= 1) return nil;
    NSRunningApplication* const live =
        [NSRunningApplication runningApplicationWithProcessIdentifier:target.pid];
    if (live == nil || live.terminated != NO) return nil;
    if (target.launchDate != nil && live.launchDate != nil) {
        if (std::fabs([live.launchDate timeIntervalSinceDate:target.launchDate]) > 0.05) {
            return nil;
        }
    }
    const std::string liveBid = nsToStd(live.bundleIdentifier);
    if (!target.bundleId.empty() && !liveBid.empty() && liveBid != target.bundleId) return nil;
    if (!isRunningAppSafeToClose(live)) return nil;
    return live;
}

bool waitUntilPidGone(const VerifiedMacTarget& target, int64_t timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (reverifyRunningTarget(target) == nil) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(MAC_POLL_STEP_MS));
    }
    return reverifyRunningTarget(target) == nil;
}

std::filesystem::path macAppSupportDir() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] == '\0') return {};
    return std::filesystem::path(home) / "Library" / "Application Support";
}

std::filesystem::path macSteamRootDir() {
    const std::filesystem::path base = macAppSupportDir();
    if (base.empty()) return {};
    const std::filesystem::path p = base / "Steam";
    std::error_code ec;
    return std::filesystem::is_directory(p, ec) ? p : std::filesystem::path();
}

std::string renderMacAppIconPng(NSString* appPath) {
    @autoreleasepool {
        if (appPath == nil || [appPath length] == 0U) return {};
        NSImage* const icon = [[NSWorkspace sharedWorkspace] iconForFile:appPath];
        if (icon == nil) return {};
        constexpr NSInteger SIZE = 512;
        NSBitmapImageRep* const rep =
            [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                    pixelsWide:SIZE
                                                    pixelsHigh:SIZE
                                                 bitsPerSample:8
                                               samplesPerPixel:4
                                                      hasAlpha:YES
                                                      isPlanar:NO
                                                colorSpaceName:NSCalibratedRGBColorSpace
                                                   bytesPerRow:0
                                                  bitsPerPixel:0];
        if (rep == nil) return {};
        rep.size = NSMakeSize(SIZE, SIZE);
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext* const ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        if (ctx != nil) {
            [NSGraphicsContext setCurrentContext:ctx];
            ctx.imageInterpolation = NSImageInterpolationHigh;
            [icon drawInRect:NSMakeRect(0, 0, SIZE, SIZE)
                    fromRect:NSZeroRect
                   operation:NSCompositingOperationSourceOver
                    fraction:1.0];
        }
        [NSGraphicsContext restoreGraphicsState];
        NSData* const pngData = [rep representationUsingType:NSBitmapImageFileTypePNG
                                                  properties:@{}];
        if (pngData == nil || pngData.length == 0U || pngData.length > MAX_ART_FILE_BYTES) {
            return {};
        }
        return {static_cast<const char*>(pngData.bytes), pngData.length};
    }
}

std::string makeMacAppGameId(std::string_view bundleId, std::string_view displayName) {
    const std::string_view src = bundleId.empty() ? displayName : bundleId;
    std::string slug;
    slug.reserve(src.size());
    for (const char ch : src) {
        const auto uch = static_cast<unsigned char>(ch);
        if (std::isalnum(uch) != 0 || ch == '.' || ch == '-' || ch == '_') {
            slug.push_back(static_cast<char>(std::tolower(uch)));
        } else if (!slug.empty() && slug.back() != '-') {
            slug.push_back('-');
        }
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "game";
    return "macapp:" + slug;
}

void scanMacAppGameBundles(LauncherScanContext& ctx,
                           std::unordered_map<std::string, std::string>& outBundlePaths,
                           std::unordered_map<std::string, std::string>& outBundleIds) {
    @autoreleasepool {
        NSFileManager* const fm = [NSFileManager defaultManager];
        NSArray<NSString*>* const roots = @[
            @"/Applications",
            [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"],
        ];
        for (NSString* root in roots) {
            NSArray<NSString*>* const items = [fm contentsOfDirectoryAtPath:root error:nil];
            if (items == nil) continue;
            for (NSString* item in items) {
                if (![[item pathExtension] isEqualToString:@"app"]) continue;
                NSString* const fullPath = [root stringByAppendingPathComponent:item];
                NSBundle* const bundle = [NSBundle bundleWithPath:fullPath];
                if (bundle == nil) continue;
                NSString* const cat =
                    [bundle objectForInfoDictionaryKey:@"LSApplicationCategoryType"];
                if (![cat isKindOfClass:[NSString class]] ||
                    ![cat hasPrefix:@"public.app-category.games"]) {
                    continue;
                }
                const std::string bundleId = nsToStd([bundle bundleIdentifier]);
                if (bundleId == STEAM_BUNDLE_ID || bundleId == "com.heroicgameslauncher.hgl" ||
                    bundleId == "com.epicgames.EpicGamesLauncher") {
                    continue;
                }
                NSString* displayName = [bundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
                if (![displayName isKindOfClass:[NSString class]] || [displayName length] == 0U) {
                    displayName = [bundle objectForInfoDictionaryKey:@"CFBundleName"];
                }
                std::string name = [displayName isKindOfClass:[NSString class]]
                                       ? nsToStd(displayName)
                                       : nsToStd([item stringByDeletingPathExtension]);
                if (name.empty()) continue;

                const std::string id = makeMacAppGameId(bundleId, name);
                if (!ctx.seenAppIds.insert(id).second) continue;

                const std::string stdPath = nsToStd([fullPath stringByStandardizingPath]);
                ScannedAppEntry scanned;
                scanned.app.id = id;
                scanned.app.kind = "game";
                scanned.app.name = name;
                scanned.app.sortTitle = normalizeSortTitle(name);
                scanned.app.source = "custom";
                scanned.app.category = "game";
                scanned.app.installed = true;
                scanned.app.closable = true;
                scanned.app.sessionModeHint = "game";

                std::string iconPng = renderMacAppIconPng(fullPath);
                if (!iconPng.empty()) {
                    ArtCandidate ic;
                    ic.inlineBytes = iconPng;
                    scanned.artCandidates[appArtVariantIndex(AppArtVariant::Icon)] = ic;
                    scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                        std::move(ic);
                }

                outBundlePaths[id] = stdPath;
                if (!bundleId.empty()) outBundleIds[id] = bundleId;
                ctx.installDirs[id] = stdPath;
                ctx.entries.push_back(std::move(scanned));
            }
        }
    }
}

struct RunningMacProc {
    pid_t pid = 0;
    std::string path;
};

std::vector<RunningMacProc> collectRunningMacGameProcs() {
    std::vector<RunningMacProc> out;
    const int bytes = ::proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (bytes <= 0) return out;
    std::vector<pid_t> pids(static_cast<size_t>(bytes) / sizeof(pid_t) + 32U, 0);
    const int filled = ::proc_listpids(PROC_ALL_PIDS, 0, pids.data(),
                                       static_cast<int>(pids.size() * sizeof(pid_t)));
    if (filled <= 0) return out;
    const size_t count = static_cast<size_t>(filled) / sizeof(pid_t);
    const pid_t selfPid = ::getpid();
    for (size_t i = 0; i < count; ++i) {
        const pid_t pid = pids[i];
        if (pid <= 1 || pid == selfPid) continue;
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (::proc_pidpath(pid, pathBuf, sizeof(pathBuf)) <= 0) continue;
        std::string path(pathBuf);
        if (!isGameProcessKillSafe(static_cast<int64_t>(pid), static_cast<int64_t>(selfPid),
                                   path)) {
            continue;
        }
        out.push_back({pid, std::move(path)});
    }
    return out;
}

std::vector<pid_t> findMacPidsInsideDir(const std::string& dirPrefix) {
    std::vector<pid_t> matched;
    if (dirPrefix.empty()) return matched;
    for (const RunningMacProc& p : collectRunningMacGameProcs()) {
        if (p.path.starts_with(dirPrefix)) matched.push_back(p.pid);
    }
    return matched;
}

} // namespace

std::vector<std::string> parseDevAppPaths(std::string_view version, std::string_view rawEnv) {
    if (!version.ends_with("-dev") || rawEnv.empty()) return {};
    std::vector<std::string> paths;
    size_t pos = 0U;
    while (pos <= rawEnv.size()) {
        const size_t sep = rawEnv.find(':', pos);
        const std::string_view part =
            (sep == std::string_view::npos) ? rawEnv.substr(pos) : rawEnv.substr(pos, sep - pos);
        std::string trimmed = trimWhitespace(part);
        if (!trimmed.empty()) paths.push_back(std::move(trimmed));
        if (sep == std::string_view::npos) break;
        pos = sep + 1U;
    }
    return paths;
}

std::string makeDevAppId(std::string_view bundleId, std::string_view displayName, size_t index) {
    const std::string_view source = bundleId.empty() ? displayName : bundleId;
    std::string slug;
    slug.reserve(source.size());
    for (const char ch : source) {
        const auto uch = static_cast<unsigned char>(ch);
        if (std::isalnum(uch) != 0 || ch == '.' || ch == '-' || ch == '_') {
            slug.push_back(static_cast<char>(std::tolower(uch)));
        } else if (!slug.empty() && slug.back() != '-') {
            slug.push_back('-');
        }
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "app-" + std::to_string(index);
    return "dev:" + slug;
}

struct MacAppsPort::Impl {
    std::vector<std::string> devPaths;
    std::atomic<bool> discoverLocalGames{true};
    std::mutex mutex;
    std::function<void()> changed;
    std::atomic<bool> alive{true};
    dispatch_queue_t watchQueue = nullptr;
    dispatch_source_t fastPollTimer = nullptr;
    std::unordered_map<pid_t, dispatch_source_t> procWatchers;
    id launchObserver = nil;
    id terminateObserver = nil;

    std::mutex metaMutex;
    std::unordered_map<std::string, std::string> installDirs;
    std::unordered_map<std::string, std::string> launchUris;
    std::unordered_map<std::string, std::string> macBundlePaths;
    std::unordered_map<std::string, std::string> macBundleIds;
    std::unique_ptr<LibraryIndexService> libraryIndex;

    LibraryScanResult scanLocalGamesCatalog() {
        LibraryScanResult result;
        if (!discoverLocalGames.load(std::memory_order_acquire)) {
            const std::lock_guard<std::mutex> lock(metaMutex);
            installDirs.clear();
            launchUris.clear();
            macBundlePaths.clear();
            macBundleIds.clear();
            return result;
        }

        LauncherScanContext ctx;
        std::unordered_map<std::string, std::string> bundlePaths;
        std::unordered_map<std::string, std::string> bundleIds;

        const std::filesystem::path appSupport = macAppSupportDir();
        // 1. Steam (store manifests + localconfig.vdf + shortcuts.vdf + custom grids + hashed
        // cache).
        const std::filesystem::path steamRoot = macSteamRootDir();
        if (!steamRoot.empty()) scanSteamRootDirectory(steamRoot, ctx);

        // 2. Heroic Games Launcher (`~/Library/Application Support/heroic`).
        if (!appSupport.empty()) {
            scanHeroicConfigDirectory(appSupport / "heroic", ctx);
            // 3. Native Epic Games Launcher manifests.
            scanEpicManifestsDirectory(
                appSupport / "Epic" / "EpicGamesLauncher" / "Data" / "Manifests", ctx);
        }

        // 4. macOS `.app` game bundles (`LSApplicationCategoryType = public.app-category.games*`).
        scanMacAppGameBundles(ctx, bundlePaths, bundleIds);

        {
            const std::lock_guard<std::mutex> lock(metaMutex);
            installDirs.clear();
            for (const auto& [id, dir] : ctx.installDirs) {
                std::string prefix = dir;
                if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');
                installDirs[id] = std::move(prefix);
            }
            launchUris = std::move(ctx.launchUris);
            macBundlePaths = std::move(bundlePaths);
            macBundleIds = std::move(bundleIds);
        }

        result.entries = std::move(ctx.entries);
        return result;
    }

    std::vector<FoundApp> buildMergedCatalog(const std::shared_ptr<Impl>& self, bool capToMaxApps) {
        @autoreleasepool {
            std::vector<FoundApp> managed;
            const std::vector<ManagedApp> apps = catalog();
            managed.reserve(apps.size());
            for (const ManagedApp& app : apps) {
                NSRunningApplication* const running = findRunningApp(app);
                if (running != nil) watchProcessExit(self, running.processIdentifier);
                const bool isRunning =
                    app.isSteam ? isSteamBigPictureRunningMac(app, running) : (running != nil);
                FoundApp fa;
                fa.id = app.id;
                fa.kind = app.kind;
                fa.name = app.name;
                fa.sortTitle = normalizeSortTitle(app.name);
                fa.running = isRunning;
                fa.source = app.isSteam ? "steam" : "custom";
                fa.category = app.isSteam ? "launcher" : "game";
                fa.closable = true;
                fa.sessionModeHint = "game";
                managed.push_back(std::move(fa));
            }

            if (!discoverLocalGames.load(std::memory_order_acquire) || !libraryIndex) {
                sortLibraryApps(managed);
                return managed;
            }

            // Share one cached LibraryIndexService snapshot across list() and library() without
            // blocking ScreenWorker inside onPort(); background scan notifies changed_ when ready.
            const auto libSnap = libraryIndex->snapshot();
            if (!libSnap || libSnap->catalogVersion == 0U) {
                libraryIndex->requestRefresh(/*immediate=*/true);
            }
            std::vector<FoundApp> games = libSnap ? libSnap->apps : std::vector<FoundApp>{};

            if (!games.empty()) {
                const auto procs = collectRunningMacGameProcs();
                std::unordered_set<std::string> runningBundleIds;
                for (NSRunningApplication* ra in
                     [[NSWorkspace sharedWorkspace] runningApplications]) {
                    if (ra.terminated != NO) continue;
                    const std::string bid = nsToStd(ra.bundleIdentifier);
                    if (!bid.empty()) runningBundleIds.insert(bid);
                }

                std::unordered_map<std::string, std::string> dirs;
                std::unordered_map<std::string, std::string> bIds;
                {
                    const std::lock_guard<std::mutex> lock(metaMutex);
                    dirs = installDirs;
                    bIds = macBundleIds;
                }
                for (FoundApp& g : games) {
                    bool isRunning = false;
                    if (const auto bIt = bIds.find(g.id); bIt != bIds.end()) {
                        isRunning = runningBundleIds.contains(bIt->second);
                    }
                    if (!isRunning) {
                        if (const auto dIt = dirs.find(g.id);
                            dIt != dirs.end() && !dIt->second.empty()) {
                            for (const RunningMacProc& p : procs) {
                                if (p.path.starts_with(dIt->second)) {
                                    isRunning = true;
                                    break;
                                }
                            }
                        }
                    }
                    g.running = isRunning;
                }
            }

            if (capToMaxApps) {
                // Keep launchers and explicit dev apps visible in list(), then fill remaining
                // slots up to MAX_APPS - 1 with top deterministically sorted discovered games.
                sortLibraryApps(games);
                std::vector<FoundApp> out = std::move(managed);
                for (FoundApp& g : games) {
                    if (out.size() + 1U >= MAX_APPS) break;
                    out.push_back(std::move(g));
                }
                sortLibraryApps(out);
                return out;
            }

            std::vector<FoundApp> out = std::move(managed);
            out.reserve(out.size() + games.size());
            for (FoundApp& g : games) out.push_back(std::move(g));
            sortLibraryApps(out);
            return out;
        }
    }

    void signalChanged() {
        if (!alive.load(std::memory_order_acquire)) return;
        std::function<void()> cb;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            cb = changed;
        }
        if (cb) cb();
    }

    void armFastPoll(const std::shared_ptr<Impl>& self) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!alive.load(std::memory_order_acquire)) return;
        if (watchQueue == nullptr) {
            watchQueue = dispatch_queue_create("com.tinkernorth.satellite.apps.watch",
                                               DISPATCH_QUEUE_SERIAL);
        }
        if (fastPollTimer != nullptr) {
            dispatch_source_cancel(fastPollTimer);
            fastPollTimer = nullptr;
        }
        dispatch_source_t timer =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, watchQueue);
        if (timer == nullptr) return;
        const dispatch_time_t stopAt = dispatch_time(DISPATCH_TIME_NOW, MAC_FAST_POLL_WINDOW_NS);
        dispatch_source_set_timer(timer,
                                  dispatch_time(DISPATCH_TIME_NOW, MAC_FAST_POLL_INTERVAL_NS),
                                  MAC_FAST_POLL_INTERVAL_NS, 25ULL * NSEC_PER_MSEC);
        std::weak_ptr<Impl> weak = self;
        dispatch_source_set_event_handler(timer, ^{
          const std::shared_ptr<Impl> strong = weak.lock();
          if (!strong || !strong->alive.load(std::memory_order_acquire)) {
              dispatch_source_cancel(timer);
              return;
          }
          strong->signalChanged();
          if (dispatch_time(DISPATCH_TIME_NOW, 0) >= stopAt) {
              const std::lock_guard<std::mutex> inner(strong->mutex);
              if (strong->fastPollTimer == timer) {
                  dispatch_source_cancel(timer);
                  strong->fastPollTimer = nullptr;
              }
          }
        });
        fastPollTimer = timer;
        dispatch_resume(timer);
    }

    void watchProcessExit(const std::shared_ptr<Impl>& self, pid_t pid) {
        if (pid <= 0) return;
        const std::lock_guard<std::mutex> lock(mutex);
        if (!alive.load(std::memory_order_acquire) || procWatchers.contains(pid)) return;
        if (watchQueue == nullptr) {
            watchQueue = dispatch_queue_create("com.tinkernorth.satellite.apps.watch",
                                               DISPATCH_QUEUE_SERIAL);
        }
        dispatch_source_t source = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid), DISPATCH_PROC_EXIT, watchQueue);
        if (source == nullptr) return;
        std::weak_ptr<Impl> weak = self;
        dispatch_source_set_event_handler(source, ^{
          const std::shared_ptr<Impl> strong = weak.lock();
          if (!strong) return;
          {
              const std::lock_guard<std::mutex> inner(strong->mutex);
              const auto it = strong->procWatchers.find(pid);
              if (it != strong->procWatchers.end()) {
                  dispatch_source_cancel(it->second);
                  strong->procWatchers.erase(it);
              }
          }
          strong->signalChanged();
        });
        procWatchers[pid] = source;
        dispatch_resume(source);
    }

    std::vector<ManagedApp> catalog() const {
        std::vector<ManagedApp> out;
        if (const std::optional<std::string> steamPath = findSteamBundlePath()) {
            ManagedApp steam;
            steam.id = std::string(STEAM_APP_ID);
            steam.kind = std::string(STEAM_APP_ID);
            steam.name = "Steam Big Picture";
            steam.bundlePath = *steamPath;
            steam.bundleId = std::string(STEAM_BUNDLE_ID);
            steam.isSteam = true;
            out.push_back(std::move(steam));
        }
        for (size_t i = 0U; i < devPaths.size(); ++i) {
            if (std::optional<ManagedApp> dev = inspectDevBundle(devPaths[i], i)) {
                out.push_back(std::move(*dev));
            }
        }
        return out;
    }

    std::optional<ManagedApp> findById(const std::string& id) const {
        const std::vector<ManagedApp> apps = catalog();
        for (const ManagedApp& app : apps) {
            if (app.id == id) return app;
        }
        return std::nullopt;
    }

    void teardown() {
        alive.store(false, std::memory_order_release);
        if (libraryIndex) libraryIndex->stop();
        NSNotificationCenter* const nc = [[NSWorkspace sharedWorkspace] notificationCenter];
        std::unordered_map<pid_t, dispatch_source_t> toCancel;
        dispatch_source_t pollTimer = nullptr;
        id launchObs = nil;
        id termObs = nil;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            changed = nullptr;
            toCancel.swap(procWatchers);
            pollTimer = fastPollTimer;
            fastPollTimer = nullptr;
            launchObs = launchObserver;
            termObs = terminateObserver;
            launchObserver = nil;
            terminateObserver = nil;
        }
        if (pollTimer != nullptr) dispatch_source_cancel(pollTimer);
        if (launchObs != nil) [nc removeObserver:launchObs];
        if (termObs != nil) [nc removeObserver:termObs];
        for (auto& [pid, source] : toCancel) {
            if (source != nullptr) dispatch_source_cancel(source);
        }
    }
};

MacAppsPort::MacAppsPort() : MacAppsPort(SATELLITE_VERSION, devAppsFromEnvironment()) {}

MacAppsPort::MacAppsPort(std::string_view version, std::string_view devAppsEnv)
    : impl_(std::make_shared<Impl>()) {
    impl_->devPaths = parseDevAppPaths(version, devAppsEnv);
    std::weak_ptr<Impl> weak = impl_;
    LibraryIndexService::Config idxCfg;
    idxCfg.scanDebounce = DEFAULT_LIBRARY_SCAN_DEBOUNCE;
    idxCfg.maxCacheBytes = MAX_ART_CACHE_BYTES;
    idxCfg.onSnapshotUpdated = [weak](uint64_t) {
        if (const auto strong = weak.lock()) strong->signalChanged();
    };
    impl_->libraryIndex = std::make_unique<LibraryIndexService>(
        [weak]() -> LibraryScanResult {
            if (const auto strong = weak.lock()) return strong->scanLocalGamesCatalog();
            return {};
        },
        std::move(idxCfg));
    impl_->libraryIndex->start();
    impl_->libraryIndex->requestRefresh(/*immediate=*/true);
}

MacAppsPort::~MacAppsPort() { impl_->teardown(); }

void MacAppsPort::setDiscoverLocalGames(bool enabled) {
    const bool prev = impl_->discoverLocalGames.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled && impl_->libraryIndex) {
        impl_->libraryIndex->requestRefresh(/*immediate=*/true);
    }
}

std::vector<FoundApp> MacAppsPort::list() {
    return impl_->buildMergedCatalog(impl_, /*capToMaxApps=*/true);
}

std::vector<FoundApp> MacAppsPort::library() {
    return impl_->buildMergedCatalog(impl_, /*capToMaxApps=*/false);
}

std::optional<AppArtFile> MacAppsPort::appArt(const std::string& id, std::string_view variant) {
    const ArtLookupResult res = lookupArt(id, variant, {});
    if (res.status == ArtLookupStatus::Found) return res.file;
    return std::nullopt;
}

ArtLookupResult MacAppsPort::lookupArt(const std::string& id, std::string_view variant,
                                       std::string_view ifNoneMatch, bool allowFallback) {
    if (!impl_->libraryIndex) {
        return {ArtLookupStatus::NotFound, std::nullopt, {}, parseAppArtVariant(variant), {}};
    }
    return impl_->libraryIndex->getArt(id, variant, ifNoneMatch, allowFallback);
}

uint64_t MacAppsPort::catalogVersion() const {
    if (!impl_->libraryIndex) return 0;
    const auto snap = impl_->libraryIndex->snapshot();
    return snap ? snap->catalogVersion : 0U;
}

void MacAppsPort::requestLibraryRefresh(bool immediate) {
    if (impl_->libraryIndex) impl_->libraryIndex->requestRefresh(immediate);
}

std::optional<int64_t> MacAppsPort::start(const std::string& id) {
    @autoreleasepool {
        if (const auto steamId = parseSteamAppIdString(id)) {
            NSWorkspace* const ws = [NSWorkspace sharedWorkspace];
            NSWorkspaceOpenConfiguration* const config =
                [NSWorkspaceOpenConfiguration configuration];
            config.activates = YES;
            NSURL* const url =
                [NSURL URLWithString:stdToNs("steam://rungameid/" + std::to_string(*steamId))];
            [ws openURL:url configuration:config completionHandler:nil];
            impl_->armFastPoll(impl_);
            return std::nullopt;
        }
        const std::optional<ManagedApp> app = impl_->findById(id);
        if (!app) {
            std::string uri;
            std::string bundlePath;
            {
                const std::lock_guard<std::mutex> lock(impl_->metaMutex);
                if (const auto it = impl_->launchUris.find(id); it != impl_->launchUris.end()) {
                    uri = it->second;
                }
                if (const auto it = impl_->macBundlePaths.find(id);
                    it != impl_->macBundlePaths.end()) {
                    bundlePath = it->second;
                }
            }
            NSWorkspace* const ws = [NSWorkspace sharedWorkspace];
            NSWorkspaceOpenConfiguration* const config =
                [NSWorkspaceOpenConfiguration configuration];
            config.activates = YES;
            if (!uri.empty()) {
                NSURL* const url = [NSURL URLWithString:stdToNs(uri)];
                if (url == nil) return ERR_APP_NOT_FOUND;
                [ws openURL:url configuration:config completionHandler:nil];
                impl_->armFastPoll(impl_);
                return std::nullopt;
            }
            if (!bundlePath.empty()) {
                NSURL* const bundleUrl = [NSURL fileURLWithPath:stdToNs(bundlePath)];
                [ws openApplicationAtURL:bundleUrl configuration:config completionHandler:nil];
                impl_->armFastPoll(impl_);
                return std::nullopt;
            }
            return ERR_APP_NOT_FOUND;
        }

        NSWorkspace* const ws = [NSWorkspace sharedWorkspace];
        NSWorkspaceOpenConfiguration* const config = [NSWorkspaceOpenConfiguration configuration];
        config.activates = YES;

        // Shared completion holder so a timed-out LaunchServices callback never touches stack data.
        struct LaunchOutcome {
            dispatch_semaphore_t sem = nullptr;
            std::mutex mtx;
            std::optional<int64_t> errorCode;
            pid_t pid = 0;
        };
        auto outcome = std::make_shared<LaunchOutcome>();
        outcome->sem = dispatch_semaphore_create(0);

        std::weak_ptr<Impl> weakImpl = impl_;
        const auto onComplete = ^(NSRunningApplication* launched, NSError* error) {
          {
              const std::lock_guard<std::mutex> lock(outcome->mtx);
              if (error != nil) {
                  outcome->errorCode = static_cast<int64_t>(error.code);
              } else if (launched != nil) {
                  outcome->pid = launched.processIdentifier;
              }
          }
          if (const std::shared_ptr<Impl> strong = weakImpl.lock()) {
              if (launched != nil) strong->watchProcessExit(strong, launched.processIdentifier);
              strong->signalChanged();
          }
          dispatch_semaphore_signal(outcome->sem);
        };

        if (app->isSteam && findRunningApp(*app) != nil) {
            NSURL* const steamUrl = [NSURL URLWithString:@"steam://open/bigpicture"];
            [ws openURL:steamUrl configuration:config completionHandler:onComplete];
        } else {
            if (app->isSteam) config.arguments = @[ @"-bigpicture" ];
            NSURL* const bundleUrl = [NSURL fileURLWithPath:stdToNs(app->bundlePath)];
            [ws openApplicationAtURL:bundleUrl configuration:config completionHandler:onComplete];
        }

        const dispatch_time_t limit =
            dispatch_time(DISPATCH_TIME_NOW, LAUNCH_WAIT_SECONDS * NSEC_PER_SEC);
        const long waited = dispatch_semaphore_wait(outcome->sem, limit);
        if (waited != 0) return std::nullopt;

        const std::lock_guard<std::mutex> lock(outcome->mtx);
        return outcome->errorCode;
    }
}

void MacAppsPort::bringForward(const std::string& id) {
    @autoreleasepool {
        const std::optional<ManagedApp> app = impl_->findById(id);
        if (!app) return;
        NSRunningApplication* const running = findRunningApp(*app);
        if (running == nil) return;
        const BOOL activated = [running activateWithOptions:NSApplicationActivateAllWindows];
        if (activated == NO && app->isSteam) {
            NSURL* const steamUrl = [NSURL URLWithString:@"steam://open/bigpicture"];
            NSWorkspaceOpenConfiguration* const config =
                [NSWorkspaceOpenConfiguration configuration];
            config.activates = YES;
            [[NSWorkspace sharedWorkspace] openURL:steamUrl
                                     configuration:config
                                 completionHandler:nil];
        }
    }
}

AppCloseAttempt MacAppsPort::askToClose(const std::string& id, bool force) {
    @autoreleasepool {
        if (isAppIdDenylisted(id) || id == DESKTOP_APP_ID) return AppCloseAttempt::Refused;
        std::optional<ManagedApp> app = impl_->findById(id);
        if (!app) {
            std::string dirPrefix;
            std::string bundlePath;
            std::string bundleId;
            {
                const std::lock_guard<std::mutex> lock(impl_->metaMutex);
                if (const auto it = impl_->installDirs.find(id); it != impl_->installDirs.end()) {
                    dirPrefix = it->second;
                }
                if (const auto it = impl_->macBundlePaths.find(id);
                    it != impl_->macBundlePaths.end()) {
                    bundlePath = it->second;
                }
                if (const auto it = impl_->macBundleIds.find(id); it != impl_->macBundleIds.end()) {
                    bundleId = it->second;
                }
            }
            if (!bundlePath.empty()) {
                ManagedApp macGame;
                macGame.id = id;
                macGame.kind = "game";
                macGame.name = id;
                macGame.bundlePath = std::move(bundlePath);
                macGame.bundleId = std::move(bundleId);
                app = std::move(macGame);
            } else {
                if (dirPrefix.empty()) {
                    return parseSteamAppIdString(id).has_value() ? AppCloseAttempt::AlreadyStopped
                                                                 : AppCloseAttempt::Refused;
                }
                const std::vector<pid_t> pids = findMacPidsInsideDir(dirPrefix);
                if (pids.empty()) {
                    impl_->signalChanged();
                    return AppCloseAttempt::AlreadyStopped;
                }
                bool signaled = false;
                const int sig = force ? SIGKILL : SIGTERM;
                for (const pid_t pid : pids) {
                    if (::kill(pid, sig) == 0) signaled = true;
                }
                impl_->armFastPoll(impl_);
                return signaled ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
            }
        }
        if (!app) return AppCloseAttempt::Refused;
        if (isBundleIdDenylisted(app->bundleId) || isProcessNameDenylisted(app->bundlePath) ||
            isProcessNameDenylisted(app->name)) {
            return AppCloseAttempt::Refused;
        }
        NSRunningApplication* const running = findRunningApp(*app);
        if (running == nil) {
            impl_->signalChanged();
            return AppCloseAttempt::AlreadyStopped;
        }
        if (!isRunningAppSafeToClose(running)) return AppCloseAttempt::Refused;

        VerifiedMacTarget target;
        target.pid = running.processIdentifier;
        target.launchDate = running.launchDate;
        target.bundleId = nsToStd(running.bundleIdentifier);
        target.processName = running.executableURL != nil
                                 ? nsToStd(running.executableURL.lastPathComponent)
                                 : nsToStd(running.localizedName);
        impl_->watchProcessExit(impl_, target.pid);

        if (!force) {
            if (app->isSteam) {
                if (!isSteamBigPictureRunningMac(*app, running)) {
                    impl_->signalChanged();
                    return AppCloseAttempt::AlreadyStopped;
                }
                NSURL* const closeUrl = [NSURL URLWithString:@"steam://close/bigpicture"];
                NSWorkspaceOpenConfiguration* const config =
                    [NSWorkspaceOpenConfiguration configuration];
                config.activates = NO;
                [[NSWorkspace sharedWorkspace] openURL:closeUrl
                                         configuration:config
                                     completionHandler:nil];
                const auto deadline = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(MAC_STEAM_CLOSE_WAIT_MS);
                while (std::chrono::steady_clock::now() < deadline) {
                    NSRunningApplication* const live = findRunningApp(*app);
                    if (!isSteamBigPictureRunningMac(*app, live)) {
                        impl_->signalChanged();
                        return AppCloseAttempt::AlreadyStopped;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(150));
                }
                NSRunningApplication* const live = reverifyRunningTarget(target);
                if (live == nil || !isSteamBigPictureRunningMac(*app, live)) {
                    impl_->signalChanged();
                    return AppCloseAttempt::AlreadyStopped;
                }
                // Do NOT terminate the whole Steam desktop app on polite Big Picture close:
                // report Requested so D-96 can offer explicit Force close if Big Picture hung.
                impl_->armFastPoll(impl_);
                return AppCloseAttempt::Requested;
            }

            const BOOL ok = [running terminate];
            if (ok == NO) return AppCloseAttempt::Refused;
            if (waitUntilPidGone(target, MAC_GRACEFUL_CHECK_MS)) {
                impl_->signalChanged();
                return AppCloseAttempt::AlreadyStopped;
            }
            impl_->armFastPoll(impl_);
            return AppCloseAttempt::Requested;
        }

        // Force close (`force == true`): polite terminate brief grace -> verified
        // forceTerminate -> verified SIGKILL, always guarded by PID + launchDate + denylist.
        if (NSRunningApplication* const live = reverifyRunningTarget(target)) {
            if ([live terminate] != NO && waitUntilPidGone(target, MAC_FORCE_TERMINATE_GRACE_MS)) {
                impl_->signalChanged();
                return AppCloseAttempt::AlreadyStopped;
            }
        }
        if (NSRunningApplication* const live = reverifyRunningTarget(target)) {
            if ([live forceTerminate] != NO && waitUntilPidGone(target, MAC_FORCE_WAIT_MS)) {
                impl_->signalChanged();
                return AppCloseAttempt::AlreadyStopped;
            }
        }
        if (reverifyRunningTarget(target) != nil) {
            if (::kill(target.pid, SIGKILL) == 0 && waitUntilPidGone(target, MAC_SIGKILL_WAIT_MS)) {
                impl_->signalChanged();
                return AppCloseAttempt::AlreadyStopped;
            }
        }
        impl_->armFastPoll(impl_);
        return reverifyRunningTarget(target) == nil ? AppCloseAttempt::AlreadyStopped
                                                    : AppCloseAttempt::Requested;
    }
}

void MacAppsPort::cancelStart(const std::string& id, bool force) {
    if (isAppIdDenylisted(id) || id == DESKTOP_APP_ID) return;
    if (askToClose(id, force) == AppCloseAttempt::Refused) impl_->armFastPoll(impl_);
}

void MacAppsPort::setChangeCallback(std::function<void()> changed) {
    @autoreleasepool {
        NSNotificationCenter* const nc = [[NSWorkspace sharedWorkspace] notificationCenter];
        id oldLaunch = nil;
        id oldTerm = nil;
        {
            const std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->changed = std::move(changed);
            oldLaunch = impl_->launchObserver;
            oldTerm = impl_->terminateObserver;
            impl_->launchObserver = nil;
            impl_->terminateObserver = nil;
        }
        if (oldLaunch != nil) [nc removeObserver:oldLaunch];
        if (oldTerm != nil) [nc removeObserver:oldTerm];

        std::weak_ptr<Impl> weak = impl_;
        const auto notify = ^(NSNotification* /*note*/) {
          if (const std::shared_ptr<Impl> strong = weak.lock()) strong->signalChanged();
        };
        id launchObs = [nc addObserverForName:NSWorkspaceDidLaunchApplicationNotification
                                       object:nil
                                        queue:nil
                                   usingBlock:notify];
        id termObs = [nc addObserverForName:NSWorkspaceDidTerminateApplicationNotification
                                     object:nil
                                      queue:nil
                                 usingBlock:notify];
        const std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->alive.load(std::memory_order_acquire)) {
            impl_->launchObserver = launchObs;
            impl_->terminateObserver = termObs;
        } else {
            [nc removeObserver:launchObs];
            [nc removeObserver:termObs];
        }
    }
}

} // namespace satellite::screen
