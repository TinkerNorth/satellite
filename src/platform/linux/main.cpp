// SPDX-License-Identifier: LGPL-3.0-or-later
// Linux entry point / composition root. Mirrors the Windows and macOS mains.
#include "globals.h"
#include "config.h"
#include "config_posix.h"
#include "crypto.h"
#include "file_log.h"
#include "gamepad_adapter.h"
#include "linux_session_watcher.h"
#include "netlink_rejoin.h"
#include "process_barrier.h"
#include "platform/linux/linux_clipboard_bridge.h"
#include "tray.h"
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
#include "core/screen/gf_kernel.h"
#include "app/audio_settings.h"
#include "app/cast_host.h"
#include "app/screen_host.h"
#include "app/screen_settings.h"
#include "platform/linux/screen/linux_screen_sign.h"
#include "platform/linux/screen/x11_capture.h"

#include "core/ipv4_util.h"
#include "core/session_service.h"
#include "core/update_service.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/bits.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "adapters/crash_adapter.h"
#include "core/crash_reporting.h"
#include "core/checked_io.h"

namespace crash = satellite::crash;

#ifdef SATELLITE_HAS_TRAY
#include <glib-unix.h>
#include <gtk/gtk.h>
#endif

static int g_netlinkWakePipe[2] = {-1, -1};

static void openNetlinkWakePipe() {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) return;
    for (int fd : fds) {
        const int fdFlags = ::fcntl(fd, F_GETFD, 0);
        if (fdFlags >= 0) {
            ::fcntl(fd, F_SETFD,
                    satellite::bits::asInt32(satellite::bits::asUint32(fdFlags) |
                                             satellite::bits::asUint32(FD_CLOEXEC)));
        }
        const int stFlags = ::fcntl(fd, F_GETFL, 0);
        if (stFlags >= 0) {
            ::fcntl(fd, F_SETFL,
                    satellite::bits::asInt32(satellite::bits::asUint32(stFlags) |
                                             satellite::bits::asUint32(O_NONBLOCK)));
        }
    }
    g_netlinkWakePipe[0] = fds[0];
    g_netlinkWakePipe[1] = fds[1];
}

static void wakeNetlinkWatcher() {
    if (g_netlinkWakePipe[1] < 0) return;
    const char b = 1;
    ssize_t n = 0;
    do { n = ::write(g_netlinkWakePipe[1], &b, 1); } while (n < 0 && errno == EINTR);
}

static void closeNetlinkWakePipe() {
    for (int& fd : g_netlinkWakePipe) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

static void waitNetlinkRetryMs(int ms) {
    if (g_netlinkWakePipe[0] >= 0) {
        struct pollfd pfd{g_netlinkWakePipe[0], POLLIN, 0};
        ::poll(&pfd, 1, ms);
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}

// Force an mDNS multicast rejoin whenever the kernel reports address or link
// churn (suspend/resume, DHCP renew, cable replug). Linux counterpart of the
// Windows NotifyAddrChange + WM_POWERBROADCAST triggers: without it, a host
// whose interface bounced across sleep/wake but kept the same DHCP lease holds
// a dead multicast membership forever — the responder's periodic sweep only
// rejoins when the bound IP actually changed. A wake that renegotiates the
// link always emits RTM_NEWLINK/RTM_NEWADDR even when the address is reused.
static void netlinkWatcherThread() {
    ScopedThreadRole role(ThreadRole::Background);
    using namespace std::chrono;
    auto lastSignal = steady_clock::time_point{};
    while (g_appRunning.load(std::memory_order_relaxed)) {
        const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
        if (fd < 0) {
            waitNetlinkRetryMs(2000);
            continue;
        }
        struct sockaddr_nl addr{};
        addr.nl_family = AF_NETLINK;
        addr.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            waitNetlinkRetryMs(2000);
            continue;
        }
        while (g_appRunning.load(std::memory_order_relaxed)) {
            struct pollfd pfds[2]{};
            pfds[0] = {fd, POLLIN, 0};
            nfds_t nfds = 1;
            int timeoutMs = 500;
            if (g_netlinkWakePipe[0] >= 0) {
                pfds[1] = {g_netlinkWakePipe[0], POLLIN, 0};
                nfds = 2;
                timeoutMs = -1;
            }
            const int rc = ::poll(pfds, nfds, timeoutMs);
            if (rc < 0) {
                if (errno == EINTR) continue;
                break; // rebuild the socket
            }
            if (rc == 0) continue;
            if (nfds == 2 && pfds[1].revents != 0) break;
            const uint32_t revents = satellite::bits::u32(static_cast<uint16_t>(pfds[0].revents));
            const uint32_t errMask = satellite::bits::asUint32(POLLERR) |
                                     satellite::bits::asUint32(POLLHUP) |
                                     satellite::bits::asUint32(POLLNVAL);
            if (satellite::bits::anySet(revents, errMask)) {
                break; // ENOBUFS or socket error: rebuild and resync
            }
            if (!satellite::bits::anySet(revents, satellite::bits::asUint32(POLLIN))) { continue; }
            alignas(4) char buf[8192];
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break; // ENOBUFS after an event storm: rebuild and resync
            if (!netwatch::batchWantsRejoin(buf, static_cast<size_t>(n))) continue;
            // Collapse the NEWLINK/NEWADDR burst a single reconfiguration
            // emits; the responder does a full announce per forced rejoin.
            const auto now = steady_clock::now();
            if (lastSignal != steady_clock::time_point{} && now - lastSignal < seconds(2)) {
                continue;
            }
            lastSignal = now;
            requestMdnsRejoin();
        }
        ::close(fd);
    }
}

// Stops accepting: the servers close and every worker loop sees the flag.
static void stopServers(HttpServers& servers) {
    g_appRunning = false;
    wakeReceiver();
    wakeDiscovery();
    wakeMdnsResponder();
    wakeNetlinkWatcher();
    stopHttpServers(servers);
}

// Block SIGINT/SIGTERM so the headless loop can sigwait them on the main thread
// rather than default-terminating during a worker's blocking syscall (recvfrom,
// accept). SIGPIPE is blocked too; it fires on httplib mid-write disconnects.
static void installHeadlessSignalHandling(sigset_t& set) {
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

#ifdef SATELLITE_HAS_TRAY
// Bridge SIGINT/SIGTERM into the GTK main loop (g_unix_signal_add pipes the
// signal so this fires on the main loop, not the delivering thread). main
// stops the servers once the loop has returned, as it does after the Quit item.
static gboolean onTraySignal(gpointer) {
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}
#endif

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

// web/ in priority order: side-by-side (dev), FHS-from-prefix, manual sudo
// install, then package install; the dev location when none exists yet.
static std::string resolveWebDir() {
    const std::string exeDir = getExeDir();
    const std::string candidates[] = {
        exeDir + "/web",
        exeDir + "/../share/satellite/web",
        "/usr/local/share/satellite/web",
        "/usr/share/satellite/web",
    };
    for (const auto& c : candidates) {
        struct stat st;
        if (stat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return c;
    }
    return exeDir + "/web";
}

// The service's threads, joined in the order they were started.
struct Workers {
    std::thread recv;
    std::thread admin;
    std::thread client;
    std::thread disc;
    std::thread mdns;
    std::thread netlink;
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
    w.netlink = std::thread(netlinkWatcherThread);
    return w;
}

static void joinWorkers(Workers& w) {
    w.recv.join();
    w.admin.join();
    if (w.client.joinable()) w.client.join();
    w.disc.join();
    w.mdns.join();
    w.netlink.join();
}

// The tray-driven GTK loop on the main thread. False when the tray could not
// come up (no display server, GTK init failure, a build without
// SATELLITE_HAS_TRAY), in which case the headless loop runs instead.
static bool runTrayLoop(UpdateService& updates, SessionService& sessions,
                        satellite::screen::ScreenService& screen,
                        satellite::screen::linuxos::LinuxScreenSign& screenSign) {
    static_cast<void>(screenSign);
    if (!addTrayIcon(updates, sessions, screen)) return false;
#ifdef SATELLITE_HAS_TRAY
    // Ignore SIGPIPE (httplib disconnects); bridge SIGINT/SIGTERM to GTK.
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        satellite::io::stderrWritten(std::fprintf(
            stderr, "satellite: cannot ignore SIGPIPE; a dropped client may end it\n"));
    }
    g_unix_signal_add(SIGINT, onTraySignal, nullptr);
    g_unix_signal_add(SIGTERM, onTraySignal, nullptr);
    // Reverse-pairing: a dish request raises a native notification with
    // Accept/Decline so the operator never has to open the web UI.
    setPairRequestListener(notifyPairRequestLinux);
    setPairChangeListener(requestTrayRefresh);
    gtk_main();
    removeTrayIcon();
    return true;
#else
    static_cast<void>(screenSign);
    return false;
#endif
}

// The headless loop: the main thread waits for SIGINT or SIGTERM (SIGPIPE only
// wakes it).
static void runHeadlessLoop() {
    sigset_t sigset;
    installHeadlessSignalHandling(sigset);
    int sig = 0;
    while (sigwait(&sigset, &sig) == 0 && sig == SIGPIPE) {}
}

// No command line: everything is configured through the web UI and the
// config file, so the entry point takes none.
//
// Long on purpose: the composition root. Every collaborator lives on this
// stack in the order it must be constructed, and the shutdown below mirrors
// that order; a helper per step would move the lifetimes out of sight.
int main() {
    ScopedThreadRole role(ThreadRole::Gui);
    // Initialize Xlib thread safety before GTK3 or X11 capture opens any display.
    satellite::screen::linuxos::ensureX11ThreadsInitialized();
    if (!startNetwork() || !startCrypto()) return 1;
    LogAdapter logAdapter;
    // Before the config is read: a release before 2.4.0 left it readable by
    // other accounts, and only a save would narrow it otherwise.
    const std::vector<PrivateFileReport> privateFiles = narrowPrivateFiles(configDir());
    g_configStore =
        std::make_unique<ConfigStore>(loadConfigSeedingAutostart(), saveConfig, &logAdapter);

    // Nothing else claims the fatal signals on Linux, so this is the only
    // crash recorder satellite has here. It still arms only behind the
    // operator's opt-in and a DSN this build actually carries.
    crash::init(g_configStore->current()->crashReporting, crash::databaseDirFor(configPath()));

    lifecycle::startFileLogger(lifecycle::logDir());
    logPrivateFiles(privateFiles);

    GamepadAdapter gamepadAdapter;
    // Pre-open host-global virtual pointer & keyboard uinput nodes on cold startup
    // so zero-controller desktop/GameStream sessions work immediately.
    gamepadAdapter.ensureInputDevicesOpen();
    ClientAdapter clientAdapter;
    satellite::screen::ScreenEpoch screenEpoch(screenEpochStart());
    // See the Windows main for why the codec is injected rather than built
    // into the core. uinput has no audio endpoint to feed today, but the
    // service's audio paths are platform-neutral and stay wired the same way.
    satellite::audio::OpusCodecFactory audioCodecs;
    SessionService svc(gamepadAdapter, clientAdapter, logAdapter, deriveSessionKey, &audioCodecs,
                       processbarrier::registerPrivateExpedited());
    svc.setKeyDeriverEx(deriveSessionKeyEx);
    svc.setAudioPolicy(audioPolicyFromConfig);
    svc.setMousePolicy(mouseControlAllowedFromConfig);
    svc.setKeyboardPolicy(keyboardControlAllowedFromConfig);
    svc.setClipboardPolicy(clipboardSyncAllowedFromConfig);
    g_webDir = resolveWebDir();
    satellite::screen::ScreenHostCallbacks screenCallbacks;
    screenCallbacks.loadRestoreToken = [] { return g_configStore->current()->screenRestoreToken; };
    screenCallbacks.saveRestoreToken = [](const std::string& token) {
        g_configStore->update([&token](Config& cfg) {
            if (cfg.screenRestoreToken == token) return false;
            cfg.screenRestoreToken = token;
            return true;
        });
    };
    auto castMedia = std::make_shared<satellite::cast::CastMediaBridge>();
    const satellite::screen::ScreenHostPorts screenPorts =
        satellite::screen::ScreenHostPorts::forThisRun(
            satellite::cast::castPort(SATELLITE_VERSION, castMedia), &logAdapter,
            std::move(screenCallbacks));
    satellite::screen::ScreenWaits screenWaits;
    screenWaits.launcherHandoffGrace =
        std::chrono::microseconds(satellite::screen::LAUNCHER_HANDOFF_GRACE_US);
    satellite::screen::ScreenService screen(
        screenPorts.refs(), screenSettingsFromConfig(), svc, screenEpoch, logAdapter,
        satellite::screen::fastestGfKernel().multiplyAdd, screenWaits, castMedia);
    satellite::linuxos::LinuxClipboardBridge clipboardBridge;
    svc.setClipboardCallback([&clipboardBridge](uint32_t token, const ClipboardMessage& msg) {
        clipboardBridge.onClientClipboard(token, msg);
    });
    svc.setSessionModeCallback([&screen](uint32_t, const SessionModeMessage& msg) {
        screen.setSessionModeFromClient(msg.mode == SESSION_MODE_GAME
                                            ? satellite::screen::SessionModeKind::Game
                                            : satellite::screen::SessionModeKind::Desktop);
    });
    std::string screenSignIcon = "dish-satellite-symbolic";
    if (!g_webDir.empty()) {
        struct stat iconSt{};
        const std::string bundled = g_webDir + "/dish-satellite-symbolic.svg";
        if (stat(bundled.c_str(), &iconSt) == 0) screenSignIcon = bundled;
    }
    satellite::screen::linuxos::LinuxScreenSign screenSign(
        [&screen] { screen.stopShowing(); }, [] { return g_configStore->current()->webPort; },
        std::move(screenSignIcon));
    screen.setChangeCallback([&screen, &screenSign] {
        requestTrayRefresh();
        screenSign.sync(satellite::screen::linuxos::activeSignFromOverview(screen.overview()));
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

    LinuxUpdaterAdapter updaterAdapter("TinkerNorth", "satellite");
    UpdateService updateService(updaterAdapter, logAdapter, *g_configStore);
    updateService.setStatusCallback([](const UpdateStatusSnapshot&) { requestTrayRefresh(); });
    updateService.start();

    ControllerDbAdapter controllerDbAdapter(g_webDir + "/controllers/v1",
                                            controllerDbCacheDirFor(configPath()),
                                            controllerDbHttpGet, atomicWriteFile);
    satellite::ControllerDbService controllerDb(controllerDbAdapter, logAdapter, *g_configStore);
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

    // The routes and the servers they are registered on, here for the whole
    // run: the server threads are joined before any of these goes.
    PinRotation pins;
    const RouteServices services{
        svc,
        pins,
        &updateService,
        &controllerDb,
        &screen,
        nullptr,
        &gamestreamHost,
        &serverCertSha256Hex,
        satellite::crash::CrashControl{&satellite::crash::active, &satellite::crash::setEnabled},
    };
    HttpServers servers;
    satellite::linuxos::LinuxSessionWatcher sessionWatcher;
    sessionWatcher.start([&screen] {
        logMsg(LogLevel::INFO, "linux", "Compositor session changed; refreshing screen host");
        screen.settingsChanged();
        requestTrayRefresh();
    });
    screenSign.start();
    screen.start();
    if (const auto gsCfg = g_configStore->current(); gsCfg->gamestreamHost) {
        gamestreamHost.start(static_cast<uint16_t>(gsCfg->gamestreamHttpPort),
                             gsCfg->gamestreamAllowDoubleRefresh);
    }
    openClientServer(servers);
    openNetlinkWakePipe();
    Workers workers = startWorkers(svc, clientAdapter, servers, services);
    satellite::io::stderrWritten(std::fprintf(stderr, "%s running; web UI at http://localhost:%d\n",
                                              APP_TITLE, g_configStore->current()->webPort));

    if (!runTrayLoop(updateService, svc, screen, screenSign) || g_appRunning) {
        if (g_appRunning) runHeadlessLoop();
    }

    sessionWatcher.stop();

    stopServers(servers);
    updateService.stop();
    joinWorkers(workers);
    gamestreamHost.stop();
    screen.setChangeCallback({});
    screen.stop();
    screenSign.stop();
    closeNetlinkWakePipe();
    controllerDb.stop();

    svc.closeAllSessions();
    lifecycle::stopFileLogger();
    g_configStore->stop();

    // Flush before exit; a pending envelope is lost if the transport never
    // gets to run.
    crash::shutdown();

    netShutdown();
    return 0;
}
