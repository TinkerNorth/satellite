// SPDX-License-Identifier: LGPL-3.0-or-later
// Linux entry point / composition root. Mirrors the Windows and macOS mains.
#include "adapters/crash_adapter.h"
#include "adapters/log_adapter.h"
#include "app/runtime_host.h"
#include "app/screen_service.h"
#include "config.h"
#include "config_posix.h"
#include "core/bits.h"
#include "core/checked_io.h"
#include "core/crash_reporting.h"
#include "core/update_service.h"
#include "crypto.h"
#include "file_log.h"
#include "gamepad_adapter.h"
#include "globals.h"
#include "linux_session_watcher.h"
#include "net/mdns_responder.h"
#include "net/pairing.h"
#include "netlink_rejoin.h"
#include "platform/linux/linux_clipboard_bridge.h"
#include "platform/linux/screen/linux_screen_sign.h"
#include "platform/linux/screen/x11_capture.h"
#include "process_barrier.h"
#include "tray.h"
#include "updater_adapter.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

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
// churn (suspend/resume, DHCP renew, cable replug).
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

static void installHeadlessSignalHandling(sigset_t& set) {
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

#ifdef SATELLITE_HAS_TRAY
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

static bool runTrayLoop(satellite::app::RuntimeHost& runtime,
                        satellite::screen::linuxos::LinuxScreenSign& screenSign) {
    static_cast<void>(screenSign);
    if (!addTrayIcon(runtime)) return false;
#ifdef SATELLITE_HAS_TRAY
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        satellite::io::stderrWritten(std::fprintf(
            stderr, "satellite: cannot ignore SIGPIPE; a dropped client may end it\n"));
    }
    g_unix_signal_add(SIGINT, onTraySignal, nullptr);
    g_unix_signal_add(SIGTERM, onTraySignal, nullptr);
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

static void runHeadlessLoop() {
    sigset_t sigset;
    installHeadlessSignalHandling(sigset);
    int sig = 0;
    while (sigwait(&sigset, &sig) == 0 && sig == SIGPIPE) {}
}

int main() {
    ScopedThreadRole role(ThreadRole::Gui);
    // Initialize Xlib thread safety before GTK3 or X11 capture opens any display.
    satellite::screen::linuxos::ensureX11ThreadsInitialized();
    if (!startNetwork() || !startCrypto()) return 1;
    LogAdapter logAdapter;
    const std::vector<PrivateFileReport> privateFiles = narrowPrivateFiles(configFolder().string());
    ConfigFile configFile;
    g_configStore = std::make_unique<ConfigStore>(
        [&configFile] { return loadSettings(configFile); },
        [&configFile](const Config& cfg) { return configFile.save(cfg); }, &logAdapter);
    repairAutoStart(g_configStore->current()->autoStart);

    crash::init(g_configStore->current()->crashReporting, (configFolder() / "sentry").string());
    lifecycle::startFileLogger(lifecycle::logDir());
    logPrivateFiles(privateFiles);

    GamepadAdapter gamepadAdapter;
    // Pre-open host-global virtual pointer & keyboard uinput nodes on cold startup
    // so zero-controller desktop/GameStream sessions work immediately.
    gamepadAdapter.ensureInputDevicesOpen();
    g_webDir = resolveWebDir();

    LinuxUpdaterAdapter updaterAdapter("TinkerNorth", "satellite");
    satellite::linuxos::LinuxClipboardBridge clipboardBridge;

    satellite::app::RuntimeHostConfig hostConfig;
    hostConfig.gamepadPort = &gamepadAdapter;
    hostConfig.log = &logAdapter;
    hostConfig.updater = &updaterAdapter;
    hostConfig.configStore = g_configStore.get();
    hostConfig.webDir = g_webDir;
    hostConfig.processBarrier = processbarrier::registerPrivateExpedited();
    hostConfig.screenCallbacks.loadRestoreToken = [] {
        return g_configStore->current()->screenRestoreToken;
    };
    hostConfig.screenCallbacks.saveRestoreToken = [](const std::string& token) {
        g_configStore->update([&token](Config& cfg) {
            if (cfg.screenRestoreToken == token) return false;
            cfg.screenRestoreToken = token;
            return true;
        });
    };
    hostConfig.onClipboard = [&clipboardBridge](uint32_t token, const ClipboardMessage& msg) {
        clipboardBridge.onClientClipboard(token, msg);
    };
    hostConfig.onActivePads = [](int) { requestTrayRefresh(); };
    hostConfig.onListeningStateChanged = requestTrayRefresh;
    hostConfig.onConfigChanged = requestTrayRefresh;
    hostConfig.onUpdateStatus = [](const UpdateStatusSnapshot&) { requestTrayRefresh(); };
    satellite::app::RuntimeHost runtime(std::move(hostConfig));

    std::string screenSignIcon = "dish-satellite-symbolic";
    if (!g_webDir.empty()) {
        struct stat iconSt{};
        const std::string bundled = g_webDir + "/dish-satellite-symbolic.svg";
        if (stat(bundled.c_str(), &iconSt) == 0) screenSignIcon = bundled;
    }
    satellite::screen::linuxos::LinuxScreenSign screenSign(
        [&screen = runtime.screen()] { screen.stopShowing(); }, [] { return g_webPort.load(); },
        std::move(screenSignIcon));
    runtime.screen().setChangeCallback([&screen = runtime.screen(), &screenSign] {
        requestTrayRefresh();
        screenSign.sync(satellite::screen::linuxos::activeSignFromOverview(screen.overview()));
    });

    satellite::linuxos::LinuxSessionWatcher sessionWatcher;
    sessionWatcher.start([&screen = runtime.screen()] {
        logMsg(LogLevel::INFO, "linux", "Compositor session changed; refreshing screen host");
        screen.settingsChanged();
        requestTrayRefresh();
    });
    screenSign.start();
    runtime.start();
    openNetlinkWakePipe();
    std::thread netlinkWatcher(netlinkWatcherThread);
    satellite::io::stderrWritten(std::fprintf(stderr, "%s running; web UI at http://localhost:%d\n",
                                              APP_TITLE, g_webPort.load()));

    if (!runTrayLoop(runtime, screenSign) || g_appRunning) {
        if (g_appRunning) runHeadlessLoop();
    }

    sessionWatcher.stop();
    runtime.stopTransport();
    wakeNetlinkWatcher();
    runtime.joinWorkers();
    if (netlinkWatcher.joinable()) netlinkWatcher.join();
    runtime.stopServices();
    screenSign.stop();
    closeNetlinkWakePipe();

    lifecycle::stopFileLogger();
    g_configStore->stop();
    crash::shutdown();
    netShutdown();
    return 0;
}
