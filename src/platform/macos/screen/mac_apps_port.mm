// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_apps_port.h"

#include "core/screen/app_close_policy.h"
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

std::filesystem::path macSteamRootDir() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] == '\0') return {};
    const std::filesystem::path p =
        std::filesystem::path(home) / "Library" / "Application Support" / "Steam";
    std::error_code ec;
    return std::filesystem::is_directory(p, ec) ? p : std::filesystem::path();
}

std::string readMacFileLimited(const std::filesystem::path& p,
                               size_t maxBytes = size_t{2} * 1024U * 1024U) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec || sz == 0U || sz > maxBytes) return {};
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return {};
    std::string out(static_cast<size_t>(sz), '\0');
    f.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(f.gcount()));
    return out;
}

std::string macFileEtag(const std::filesystem::path& p) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec) return {};
    const auto mt = std::filesystem::last_write_time(p, ec);
    const auto ticks = ec ? 0LL : static_cast<long long>(mt.time_since_epoch().count());
    return "\"" + std::to_string(sz) + "-" + std::to_string(ticks) + "\"";
}

std::optional<std::filesystem::path> findMacSteamArtPath(uint64_t appId, std::string_view variant) {
    const std::filesystem::path root = macSteamRootDir();
    if (root.empty()) return std::nullopt;
    const std::filesystem::path cacheDir = root / "appcache" / "librarycache";
    std::error_code ec;
    if (!std::filesystem::is_directory(cacheDir, ec)) return std::nullopt;
    for (const std::string& rel : steamArtCandidateRelativePaths(appId, variant)) {
        std::filesystem::path cand = cacheDir / rel;
        if (std::filesystem::is_regular_file(cand, ec)) return cand;
    }
    return std::nullopt;
}

std::vector<pid_t> findMacPidsInsideDir(const std::string& dirPrefix) {
    std::vector<pid_t> matched;
    if (dirPrefix.empty()) return matched;
    const int bytes = ::proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (bytes <= 0) return matched;
    std::vector<pid_t> pids(static_cast<size_t>(bytes) / sizeof(pid_t) + 32U, 0);
    const int filled = ::proc_listpids(PROC_ALL_PIDS, 0, pids.data(),
                                       static_cast<int>(pids.size() * sizeof(pid_t)));
    if (filled <= 0) return matched;
    const size_t count = static_cast<size_t>(filled) / sizeof(pid_t);
    const pid_t selfPid = ::getpid();
    for (size_t i = 0; i < count; ++i) {
        const pid_t pid = pids[i];
        if (pid <= 1 || pid == selfPid) continue;
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (::proc_pidpath(pid, pathBuf, sizeof(pathBuf)) <= 0) continue;
        const std::string_view path(pathBuf);
        if (!path.starts_with(dirPrefix)) continue;
        if (!isGameProcessKillSafe(static_cast<int64_t>(pid), static_cast<int64_t>(selfPid),
                                   path)) {
            continue;
        }
        matched.push_back(pid);
    }
    return matched;
}

struct MacSteamGameEntry {
    FoundApp app;
    std::string commonDir;
};

std::vector<MacSteamGameEntry> discoverMacSteamGames() {
    std::vector<MacSteamGameEntry> out;
    const std::filesystem::path root = macSteamRootDir();
    if (root.empty()) return out;

    std::vector<std::string> libs = {root.string()};
    const std::string vdf = readMacFileLimited(root / "steamapps" / "libraryfolders.vdf");
    if (!vdf.empty()) {
        for (std::string& p : parseSteamLibraryFolders(vdf)) {
            if (std::find(libs.begin(), libs.end(), p) == libs.end()) libs.push_back(std::move(p));
        }
    }
    std::vector<uint64_t> seenIds;
    for (const std::string& lib : libs) {
        const std::filesystem::path steamapps = std::filesystem::path(lib) / "steamapps";
        std::error_code ec;
        if (!std::filesystem::is_directory(steamapps, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(steamapps, ec)) {
            const std::string fname = entry.path().filename().string();
            if (!fname.starts_with("appmanifest_") || !fname.ends_with(".acf")) continue;
            const auto parsed =
                parseSteamAppManifest(readMacFileLimited(entry.path(), size_t{256} * 1024U));
            if (!parsed || !parsed->fullyInstalled()) continue;
            if (isSteamToolOrRuntime(parsed->appId, parsed->name, parsed->installDir)) continue;
            if (std::find(seenIds.begin(), seenIds.end(), parsed->appId) != seenIds.end()) continue;
            seenIds.push_back(parsed->appId);

            const std::string commonDir =
                parsed->installDir.empty()
                    ? std::string()
                    : (steamapps / "common" / parsed->installDir).string() + "/";
            FoundApp fa;
            fa.id = "steam:" + std::to_string(parsed->appId);
            fa.kind = "game";
            fa.name = parsed->name;
            fa.source = "steam";
            fa.category = "game";
            fa.steamAppId = parsed->appId;
            fa.closable = true;
            fa.sessionModeHint = "game";
            if (const auto art = findMacSteamArtPath(parsed->appId, "capsule")) {
                fa.hasArt = true;
                fa.artEtag = macFileEtag(*art);
            }
            fa.running = !commonDir.empty() && !findMacPidsInsideDir(commonDir).empty();
            out.push_back({std::move(fa), commonDir});
        }
    }
    return out;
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
}

MacAppsPort::~MacAppsPort() { impl_->teardown(); }

void MacAppsPort::setDiscoverLocalGames(bool enabled) {
    impl_->discoverLocalGames.store(enabled, std::memory_order_release);
}

std::vector<FoundApp> MacAppsPort::list() {
    @autoreleasepool {
        std::vector<FoundApp> out;
        const std::vector<ManagedApp> apps = impl_->catalog();
        out.reserve(apps.size());
        for (const ManagedApp& app : apps) {
            NSRunningApplication* const running = findRunningApp(app);
            if (running != nil) impl_->watchProcessExit(impl_, running.processIdentifier);
            const bool isRunning =
                app.isSteam ? isSteamBigPictureRunningMac(app, running) : (running != nil);
            FoundApp fa;
            fa.id = app.id;
            fa.kind = app.kind;
            fa.name = app.name;
            fa.running = isRunning;
            fa.source = app.isSteam ? "steam" : "custom";
            fa.category = app.isSteam ? "launcher" : "game";
            fa.closable = true;
            fa.sessionModeHint = "game";
            out.push_back(std::move(fa));
        }
        if (impl_->discoverLocalGames.load(std::memory_order_acquire)) {
            const auto games = discoverMacSteamGames();
            for (const auto& g : games) {
                if (out.size() + 1U >= MAX_APPS) break;
                if (g.app.running) out.push_back(g.app);
            }
            for (const auto& g : games) {
                if (out.size() + 1U >= MAX_APPS) break;
                if (!g.app.running) out.push_back(g.app);
            }
        }
        return out;
    }
}

std::vector<FoundApp> MacAppsPort::library() {
    @autoreleasepool {
        std::vector<FoundApp> out;
        for (const ManagedApp& app : impl_->catalog()) {
            NSRunningApplication* const running = findRunningApp(app);
            const bool isRunning =
                app.isSteam ? isSteamBigPictureRunningMac(app, running) : (running != nil);
            FoundApp fa;
            fa.id = app.id;
            fa.kind = app.kind;
            fa.name = app.name;
            fa.running = isRunning;
            fa.source = app.isSteam ? "steam" : "custom";
            fa.category = app.isSteam ? "launcher" : "game";
            fa.closable = true;
            fa.sessionModeHint = "game";
            out.push_back(std::move(fa));
        }
        if (impl_->discoverLocalGames.load(std::memory_order_acquire)) {
            for (auto& g : discoverMacSteamGames()) out.push_back(std::move(g.app));
        }
        return out;
    }
}

std::optional<AppArtFile> MacAppsPort::appArt(const std::string& id, std::string_view variant) {
    const auto appId = parseSteamAppIdString(id);
    if (!appId) return std::nullopt;
    const auto artPath = findMacSteamArtPath(*appId, variant);
    if (!artPath) return std::nullopt;
    std::string bytes = readMacFileLimited(*artPath, size_t{8} * 1024U * 1024U);
    if (bytes.empty()) return std::nullopt;
    AppArtFile file;
    file.contentType = (artPath->extension() == ".png") ? "image/png" : "image/jpeg";
    file.etag = macFileEtag(*artPath);
    file.bytes = std::move(bytes);
    return file;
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
        if (!app) return ERR_APP_NOT_FOUND;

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
        if (const auto steamId = parseSteamAppIdString(id)) {
            const auto games = discoverMacSteamGames();
            for (const auto& g : games) {
                if (!g.app.steamAppId || *g.app.steamAppId != *steamId) continue;
                const std::vector<pid_t> pids = findMacPidsInsideDir(g.commonDir);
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
            return AppCloseAttempt::AlreadyStopped;
        }
        const std::optional<ManagedApp> app = impl_->findById(id);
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
