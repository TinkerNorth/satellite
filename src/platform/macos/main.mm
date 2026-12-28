// SPDX-License-Identifier: LGPL-3.0-or-later
// macOS entry point / Composition Root; mirrors platform/windows/main.cpp.
// Written for ARC: blocks capture reply objects and nothing here retains or
// releases by hand. CMake compiles OBJCXX without ARC unless told (see the
// set_source_files_properties in CMakeLists.txt); refuse to build that way.
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "globals.h"
#include "config.h"
#include "config_posix.h"
#include "crypto.h"
#include "file_log.h"
#include "platform/macos/mac_clipboard_bridge.h"
#include "tray.h"
#include "mac_hid_gamepad_adapter.h"
#include "updater_adapter.h"
#include "adapters/controller_db_adapter.h"
#include "core/controller_db_service.h"

#include "net/receiver.h"
#include "net/webserver.h"
#include "net/discovery.h"
#include "net/local_iface.h"
#include "net/machine_id.h"
#include "net/mdns_responder.h"
#include "net/pairing.h"
#include "net/session_crypto.h"
#include "net/tls.h"
#include "gamestream/gs_satellite_adapter.h"

#include "adapters/client_adapter.h"
#include "adapters/log_adapter.h"
#include "adapters/audio/opus_codec.h"
#include "adapters/screen/gf_kernel.h"
#include "app/audio_settings.h"
#include "app/cast_host.h"
#include "app/screen_host.h"
#include "app/screen_settings.h"
#include "platform/macos/screen/mac_screen_host.h"

#include "core/ipv4_util.h"
#include "core/session_service.h"
#include "core/update_service.h"
#include "adapters/crash_adapter.h"
#include "core/crash_reporting.h"
#include "core/checked_io.h"

namespace crash = satellite::crash;

#include <sys/stat.h>

#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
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

// Virtual gamepads need the com.apple.developer.hid.virtual.device
// entitlement (production builds). Unentitled processes run the full protocol
// stack with the historical inert-backend behavior.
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

// Said once the log file is open, so the line reaches it.
static void logPrivateFiles(const std::vector<PrivateFileReport>& reports) {
    for (const PrivateFileReport& report : reports) {
        const std::string line = privateFileLogLine(report);
        if (!line.empty()) logMsg(LogLevel::WARN, "config", line);
    }
}

// The persisted config, with the autostart flag read from where the desktop
// keeps it rather than from the file.
static Config loadConfigSeedingAutostart() {
    Config cfg = loadConfig();
    cfg.autoStart = getAutoStart();
    return cfg;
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

// The service's threads, joined in the order they were started.
struct Workers {
    std::thread recv;
    std::thread admin;
    std::thread client;
    std::thread disc;
    std::thread mdns;
};

static Workers startWorkers(SessionService& svc, ClientAdapter& clientAdapter, HttpServers& servers,
                            const RouteServices& services) {
    Workers w;
    w.recv = std::thread(receiverThread, std::ref(svc), std::ref(clientAdapter));
    const httplib::Server* const clientApi = servers.client ? &*servers.client : nullptr;
    w.admin = std::thread(adminHttpThread, std::ref(servers.admin), services, clientApi);
    if (servers.client) {
        w.client = std::thread(clientApiThread, std::ref(*servers.client), services);
    }
    w.disc = std::thread(discoveryThread);
    w.mdns = std::thread(mdnsResponderThread);
    return w;
}

static void joinWorkers(Workers& w) {
    w.recv.join();
    w.admin.join();
    if (w.client.joinable()) w.client.join();
    w.disc.join();
    w.mdns.join();
}

// The AppKit run loop on the main thread, as an accessory (no Dock icon), until
// applicationShouldTerminate: has flipped the flags.
static void runApp(SatelliteAppDelegate* delegate, UpdateService& updates, SessionService& sessions,
                   satellite::screen::ScreenService& screen) {
    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [app setDelegate:delegate];
    addTrayIcon(updates, sessions, screen);
    // Reverse-pairing: a dish request raises a native notification +
    // Accept/Decline alert so the operator never needs the web UI.
    setPairRequestListener(notifyPairRequestMac);
    setPairChangeListener(requestTrayRefresh);
    [app run];
    removeTrayIcon();
}

// No command line: everything is configured through the web UI and the
// config file, so the entry point takes none.
//
// Long on purpose: the composition root. Every collaborator lives on this
// stack in the order it must be constructed, and the shutdown below mirrors
// that order; a helper per step would move the lifetimes out of sight.
static int runSatellite() {
    @autoreleasepool {
        ScopedThreadRole role(ThreadRole::Gui);
        logBackendAvailability();
        if (!startNetwork() || !startCrypto()) return 1;
        LogAdapter logAdapter;
        // Before the config is read: a release before 2.4.0 left it readable by
        // other accounts, and only a save would narrow it otherwise.
        const std::vector<PrivateFileReport> privateFiles = narrowPrivateFiles(configDir());
        g_configStore =
            std::make_unique<ConfigStore>(loadConfigSeedingAutostart(), saveConfig, &logAdapter);

        // As on Linux: the only crash recorder here, and still gated on the
        // operator's opt-in plus a DSN this build actually carries.
        crash::init(g_configStore->current()->crashReporting, crash::databaseDirFor(configPath()));

        lifecycle::startFileLogger(lifecycle::logDir());
        logPrivateFiles(privateFiles);

        MacHidGamepadAdapter gamepadAdapter;
        ClientAdapter clientAdapter;
        satellite::screen::ScreenEpoch screenEpoch(screenEpochStart());
        // See the Windows main for why the codec is injected rather than built
        // into the core. IOHIDUserDevice has no audio endpoint to feed today,
        // but the service's audio paths are platform-neutral and stay wired
        // the same way.
        satellite::audio::OpusCodecFactory audioCodecs;
        SessionService svc(gamepadAdapter, clientAdapter, logAdapter, deriveSessionKey,
                           &audioCodecs);
        svc.setKeyDeriverEx(deriveSessionKeyEx);
        svc.setAudioPolicy(audioPolicyFromConfig);
        svc.setMousePolicy(mouseControlAllowedFromConfig);
        svc.setKeyboardPolicy(keyboardControlAllowedFromConfig);
        svc.setClipboardPolicy(clipboardSyncAllowedFromConfig);
        auto castMedia = std::make_shared<satellite::cast::CastMediaBridge>();
        const satellite::screen::ScreenHostPorts screenPorts =
            satellite::screen::makeMacScreenHostPorts(
                satellite::cast::castPort(SATELLITE_VERSION, castMedia), &logAdapter);
        satellite::screen::ScreenWaits screenWaits;
        screenWaits.launcherHandoffGrace =
            std::chrono::microseconds(satellite::screen::LAUNCHER_HANDOFF_GRACE_US);
        satellite::screen::ScreenService screen(
            screenPorts.refs(), screenSettingsFromConfig(), svc, screenEpoch, logAdapter,
            satellite::screen::fastestGfKernel().multiplyAdd, screenWaits, castMedia);
        satellite::macos::MacClipboardBridge clipboardBridge;
        svc.setClipboardCallback([&clipboardBridge](uint32_t token, const ClipboardMessage& msg) {
            clipboardBridge.onClientClipboard(token, msg);
        });
        svc.setSessionModeCallback([&screen](uint32_t, const SessionModeMessage& msg) {
            screen.setSessionModeFromClient(msg.mode == SESSION_MODE_GAME
                                                ? satellite::screen::SessionModeKind::Game
                                                : satellite::screen::SessionModeKind::Desktop);
        });
        svc.setScreenHost({[&screen] { return screen.mediaSupport(); }, screenAllowedFromConfig,
                           &screenEpoch, &clientAdapter, &screen});
        svc.setSessionWakeCallback(wakeMaintenance);
        svc.setActivePadsCallback([](int) { requestTrayRefresh(); });
        setListeningStateCallback(requestTrayRefresh);
        auto lastNetworkIface =
            std::make_shared<std::string>(g_configStore->current()->networkInterface);
        auto lastGamestream = std::make_shared<bool>(g_configStore->current()->gamestreamHost);
        auto ifaceMtx = std::make_shared<std::mutex>();
        g_configStore->setChangeCallback([lastNetworkIface, lastGamestream, ifaceMtx] {
            wakeDiscovery();
            const auto cur = g_configStore->current();
            bool mdnsChanged = false;
            {
                std::lock_guard<std::mutex> lk(*ifaceMtx);
                if (*lastNetworkIface != cur->networkInterface) {
                    *lastNetworkIface = cur->networkInterface;
                    mdnsChanged = true;
                }
                if (*lastGamestream != cur->gamestreamHost) {
                    *lastGamestream = cur->gamestreamHost;
                    mdnsChanged = true;
                }
            }
            if (mdnsChanged) requestMdnsRejoin();
            requestTrayRefresh();
        });

        MacOSUpdaterAdapter updaterAdapter("TinkerNorth", "satellite");
        UpdateService updateService(updaterAdapter, logAdapter, *g_configStore);
        updateService.setStatusCallback([](const UpdateStatusSnapshot&) { requestTrayRefresh(); });
        g_webDir = resolveWebDir();
        updateService.start();

        ControllerDbAdapter controllerDbAdapter(g_webDir + "/controllers/v1",
                                                controllerDbCacheDirFor(configPath()),
                                                controllerDbHttpGet, atomicWriteFile);
        satellite::ControllerDbService controllerDb(controllerDbAdapter, logAdapter,
                                                    *g_configStore);
        controllerDb.load();
        controllerDb.start();

        // Opt-in clean-room GameStream LAN host (off by default; zero sockets until enabled).
        satellite::gamestream::GameStreamSatelliteOptions gsOpts;
        gsOpts.isolatedTrustDir = std::filesystem::path(configPath()).parent_path() / "gamestream";
        gsOpts.uniqueId = ensureMachineId();
        gsOpts.refreshIdentity = [](satellite::gamestream::HostIdentity& id) {
            char hostBuf[128] = {};
            if (netGetHostname(hostBuf, sizeof(hostBuf)) && hostBuf[0] != '\0') {
                id.hostName = hostBuf;
            }
            const std::string iface = g_configStore->current()->networkInterface;
            uint32_t ipv4 = 0U;
            if (resolveBoundIPv4(iface, ipv4)) { id.localIp = satellite::formatIPv4Nbo(ipv4); }
            const std::string mac = primaryMacAddress(iface);
            if (!mac.empty()) { id.macAddress = mac; }
        };
        satellite::gamestream::GameStreamSatelliteAdapter gamestreamHost(std::move(gsOpts), svc,
                                                                         &screen, &logAdapter);

        // The routes and the servers they are registered on, here for the
        // whole run: the server threads are joined before any of these goes.
        PinRotation pins;
        const RouteServices services{svc,
                                     pins,
                                     &updateService,
                                     &controllerDb,
                                     &screen,
                                     openScreenPermission,
                                     &gamestreamHost,
                                     &serverCertSha256Hex};
        HttpServers servers;
        screen.setChangeCallback(requestTrayRefresh);
        screen.start();
        if (const auto gsCfg = g_configStore->current(); gsCfg->gamestreamHost) {
            gamestreamHost.start(static_cast<uint16_t>(gsCfg->gamestreamHttpPort),
                                 gsCfg->gamestreamAllowDoubleRefresh);
        }
        openClientServer(servers);
        Workers workers = startWorkers(svc, clientAdapter, servers, services);
        SatelliteAppDelegate* delegate = [[SatelliteAppDelegate alloc] initWithServers:&servers];
        runApp(delegate, updateService, svc, screen);

        // applicationShouldTerminate: has already flipped the flags; wake all
        // blocking worker threads defensively in case the run loop exited early.
        g_appRunning = false;
        wakeReceiver();
        wakeDiscovery();
        wakeMdnsResponder();
        updateService.stop();
        joinWorkers(workers);
        gamestreamHost.stop();
        screen.stop();
        controllerDb.stop();

        svc.closeAllSessions();
        lifecycle::stopFileLogger();
        g_configStore->stop();

        // Flush before exit; a pending envelope is lost otherwise.
        crash::shutdown();

        netShutdown();
    }
    return 0;
}

// The process boundary: an exception nothing below handled is still a crash,
// so the crash reporter records it, and stderr says what was thrown first.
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
