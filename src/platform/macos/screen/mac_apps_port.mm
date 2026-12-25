// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_apps_port.h"

#include "core/types.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace satellite::screen {

namespace {

constexpr int64_t ERR_APP_NOT_FOUND = -10814; // kLSApplicationNotFoundErr
constexpr int64_t LAUNCH_WAIT_SECONDS = 5;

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
    std::mutex mutex;
    std::function<void()> changed;
    std::atomic<bool> alive{true};
    dispatch_queue_t watchQueue = nullptr;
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
        id launchObs = nil;
        id termObs = nil;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            changed = nullptr;
            toCancel.swap(procWatchers);
            launchObs = launchObserver;
            termObs = terminateObserver;
            launchObserver = nil;
            terminateObserver = nil;
        }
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

std::vector<FoundApp> MacAppsPort::list() {
    @autoreleasepool {
        std::vector<FoundApp> out;
        const std::vector<ManagedApp> apps = impl_->catalog();
        out.reserve(apps.size());
        for (const ManagedApp& app : apps) {
            NSRunningApplication* const running = findRunningApp(app);
            if (running != nil) impl_->watchProcessExit(impl_, running.processIdentifier);
            out.push_back({app.id, app.kind, app.name, running != nil});
        }
        return out;
    }
}

std::optional<int64_t> MacAppsPort::start(const std::string& id) {
    @autoreleasepool {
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

void MacAppsPort::askToClose(const std::string& id) {
    @autoreleasepool {
        const std::optional<ManagedApp> app = impl_->findById(id);
        if (!app) return;
        NSRunningApplication* const running = findRunningApp(*app);
        if (running == nil) return;
        impl_->watchProcessExit(impl_, running.processIdentifier);
        // Polite terminate only; never forceTerminate.
        if ([running terminate] == NO) return;
    }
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
