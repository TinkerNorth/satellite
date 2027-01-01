// SPDX-License-Identifier: LGPL-3.0-or-later
// macOS entry point / Composition Root; mirrors platform/windows/main.cpp.
// Written for ARC: blocks capture reply objects and nothing here retains or
// releases by hand. CMake compiles OBJCXX without ARC unless told (see the
// set_source_files_properties in CMakeLists.txt); refuse to build that way.
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "adapters/crash_adapter.h"
#include "adapters/log_adapter.h"
#include "app/runtime_host.h"
#include "app/screen_service.h"
#include "config.h"
#include "config_posix.h"
#include "core/checked_io.h"
#include "core/crash_reporting.h"
#include "core/update_service.h"
#include "crypto.h"
#include "file_log.h"
#include "globals.h"
#include "mac_hid_gamepad_adapter.h"
#include "net/discovery.h"
#include "net/mdns_responder.h"
#include "net/pairing.h"
#include "net/receiver.h"
#include "net/webserver.h"
#include "platform/macos/mac_clipboard_bridge.h"
#include "platform/macos/screen/mac_screen_host.h"
#include "tray.h"
#include "updater_adapter.h"

namespace crash = satellite::crash;

#include <sys/stat.h>

#include <cstdlib>
#include <exception>
#include <memory>
#include <vector>

#import <AppKit/AppKit.h>

// Cocoa delegate: clean shutdown on terminate.
@interface SatelliteAppDelegate : NSObject <NSApplicationDelegate>
// `servers` are stopped on terminate; they outlive the run loop.
- (instancetype)initWithServers:(HttpServers*)servers;
@end

@implementation SatelliteAppDelegate {
    HttpServers* servers_;
}

- (instancetype)initWithServers:(HttpServers*)servers {
    self = [super init];
    if (self != nil) servers_ = servers;
    return self;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    g_appRunning = false;
    wakeReceiver();
    wakeDiscovery();
    wakeMdnsResponder();
    stopHttpServers(*servers_);
    const bool saved = g_configStore->flush(std::chrono::seconds(2));
    if (!saved) {
        logMsg(LogLevel::WARN, "app", "The configuration was not saved before the app quit");
    }
    lifecycle::flushFileLog(lifecycle::kLogFlushTimeoutMs);
    return NSTerminateNow;
}
@end

static void logBackendAvailability() {
    if (MacHidGamepadAdapter::runtimeAvailable()) {
        satellite::io::stderrWritten(
            std::fprintf(stderr, "[satellite] macOS virtual-DualShock-4 backend available "
                                 "(IOHIDUserDevice).\n"));
    } else {
        satellite::io::stderrWritten(
            std::fprintf(stderr, "[satellite] macOS stub build: virtual gamepads disabled "
                                 "(controller descriptors will apply as backendUnavailable).\n"));
    }
}

// Screen & System Audio Recording, in the Privacy & Security page of System Settings.
// From a route's thread, and AppKit is the main thread's.
static void openScreenPermission() {
    dispatch_async(dispatch_get_main_queue(), ^{
      NSString* const page =
          @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture";
      [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:page]];
    });
}

static bool startNetwork() {
    if (netInit()) return true;
    satellite::io::stderrWritten(std::fprintf(stderr, "Failed to initialize network subsystem\n"));
    return false;
}

static bool startCrypto() {
    if (sodiumInit()) return true;
    satellite::io::stderrWritten(std::fprintf(stderr, "Failed to initialize libsodium\n"));
    return false;
}

static void logPrivateFiles(const std::vector<PrivateFileReport>& reports) {
    for (const PrivateFileReport& report : reports) {
        const std::string line = privateFileLogLine(report);
        if (!line.empty()) logMsg(LogLevel::WARN, "config", line);
    }
}

// The settings, with what was chosen outside of them: whether Satellite starts at login, which the
// entry for it says.
static LoadedConfig loadSettings(ConfigFile& file) {
    LoadedConfig found = file.load();
    found.config.autoStart = satellite::startsAtLogin(found.config.autoStart, autoStartOwner());
    return found;
}

// Inside an .app bundle the binary lives at Contents/MacOS/; the web UI is
// staged into Contents/Resources/web by CMake. A sibling web/ directory serves
// non-bundle / dev builds.
static std::string resolveWebDir() {
    const std::string exeDir = getExeDir();
    std::string bundled = exeDir + "/../Resources/web"; // returned, so movable
    struct stat st;
    if (stat(bundled.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return bundled;
    return exeDir + "/web";
}

// The AppKit run loop on the main thread, as an accessory (no Dock icon), until
// applicationShouldTerminate: has flipped the flags.
static void runApp(SatelliteAppDelegate* delegate, satellite::app::RuntimeHost& runtime) {
    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [app setDelegate:delegate];
    addTrayIcon(runtime);
    setPairRequestListener(notifyPairRequestMac);
    setPairChangeListener(requestTrayRefresh);
    [app run];
    removeTrayIcon();
}

static int runSatellite() {
    @autoreleasepool {
        ScopedThreadRole role(ThreadRole::Gui);
        logBackendAvailability();
        if (!startNetwork() || !startCrypto()) return 1;
        LogAdapter logAdapter;
        const std::vector<PrivateFileReport> privateFiles =
            narrowPrivateFiles(configFolder().string());
        ConfigFile configFile;
        g_configStore = std::make_unique<ConfigStore>(
            [&configFile] { return loadSettings(configFile); },
            [&configFile](const Config& cfg) { return configFile.save(cfg); }, &logAdapter);
        repairAutoStart(g_configStore->current()->autoStart);

        crash::init(g_configStore->current()->crashReporting, (configFolder() / "sentry").string());
        lifecycle::startFileLogger(lifecycle::logDir());
        logPrivateFiles(privateFiles);

        MacHidGamepadAdapter gamepadAdapter;
        g_webDir = resolveWebDir();
        MacOSUpdaterAdapter updaterAdapter("TinkerNorth", "satellite");
        satellite::macos::MacClipboardBridge clipboardBridge;

        satellite::app::RuntimeHostConfig hostConfig;
        hostConfig.gamepadPort = &gamepadAdapter;
        hostConfig.log = &logAdapter;
        hostConfig.updater = &updaterAdapter;
        hostConfig.configStore = g_configStore.get();
        hostConfig.webDir = g_webDir;
        hostConfig.openScreenPermission = openScreenPermission;
        hostConfig.makeScreenPorts = [](std::unique_ptr<satellite::screen::ICastPort> cast,
                                        ILogPort* log) {
            return satellite::screen::makeMacScreenHostPorts(std::move(cast), log);
        };
        hostConfig.onClipboard = [&clipboardBridge](uint32_t token, const ClipboardMessage& msg) {
            clipboardBridge.onClientClipboard(token, msg);
        };
        hostConfig.onActivePads = [](int) { requestTrayRefresh(); };
        hostConfig.onListeningStateChanged = requestTrayRefresh;
        hostConfig.onConfigChanged = requestTrayRefresh;
        hostConfig.onUpdateStatus = [](const UpdateStatusSnapshot&) { requestTrayRefresh(); };
        satellite::app::RuntimeHost runtime(std::move(hostConfig));

        runtime.screen().setChangeCallback(requestTrayRefresh);
        runtime.start();
        SatelliteAppDelegate* delegate =
            [[SatelliteAppDelegate alloc] initWithServers:&runtime.httpServers()];
        runApp(delegate, runtime);

        // applicationShouldTerminate: has already flipped the flags; shutdown()
        // defensively wakes any remaining worker before joining & stopping.
        runtime.shutdown();
        lifecycle::stopFileLogger();
        g_configStore->stop();
        crash::shutdown();
        netShutdown();
    }
    return 0;
}

int main() {
    try {
        return runSatellite();
    } catch (const std::exception& e) {
        satellite::io::stderrWritten(
            std::fprintf(stderr, "[satellite] fatal: uncaught exception: %s\n", e.what()));
    } catch (...) {
        satellite::io::stderrWritten(
            std::fprintf(stderr, "[satellite] fatal: uncaught non-standard exception\n"));
    }
    std::abort();
}
