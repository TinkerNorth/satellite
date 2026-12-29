// SPDX-License-Identifier: LGPL-3.0-or-later
#include "globals.h"
#include "config.h"
#include "crypto.h"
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
#include "platform/windows/win_clipboard_bridge.h"
#include "tray.h"
#include "toast.h"
#include "app_lifecycle.h"
#include "shell_integration.h"

#include "vigem_adapter.h"
#include "pointer_inject.h"
#include "audio_endpoint_com.h"
#include "hidmaestro_adapter.h"
#include "hidmaestro_helper_client.h"
#include "updater_adapter.h"
#include "adapters/controller_db_adapter.h"
#include "core/controller_db_service.h"
#include "update_toast.h"
#include "ui_access.h"
#include "install_defaults_registry.h"
#include "process_barrier.h"
#include "adapters/client_adapter.h"
#include "adapters/log_adapter.h"
#include "adapters/crash_adapter.h"
#include "adapters/audio/opus_codec.h"
#include "core/screen/gf_kernel.h"
#include "app/audio_settings.h"
#include "app/cast_host.h"
#include "app/screen_host.h"
#include "app/screen_settings.h"

#include "core/gamepad_backend.h"
#include "core/gamepad_mux.h"
#include "core/ipv4_util.h"
#include "core/session_service.h"
#include "core/update_service.h"

#include <objbase.h>
#include <commctrl.h> // TaskDialogIndirect
#include <iphlpapi.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace crash = satellite::crash;

namespace {

// TaskDialogIndirect instead of MessageBox: modern styling, icon, hyperlinks.
void showFatalError(const wchar_t* title, const wchar_t* heading, const wchar_t* details) {
    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.dwFlags =
        static_cast<TASKDIALOG_FLAGS>(static_cast<unsigned>(TDF_USE_HICON_MAIN) |
                                      static_cast<unsigned>(TDF_ALLOW_DIALOG_CANCELLATION));
    cfg.pszWindowTitle = title;
    cfg.pszMainInstruction = heading;
    cfg.pszContent = details;
    // IDI_ERROR is MAKEINTRESOURCE-wrapped; LoadIconW's A/W split keys off the pointer.
    cfg.hMainIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_ERROR));
    cfg.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    TaskDialogIndirect(&cfg, nullptr, nullptr, nullptr);
}

HANDLE g_addrWatcherStopEvent = nullptr;

// Acquires 1 ms Windows timer resolution whenever at least one virtual pad OR
// an active screen/sound stream is running, releasing back to tickless idle
// once both drop to zero.
class HighResTimerGuard {
  public:
    HighResTimerGuard() = default;
    ~HighResTimerGuard() { setActiveLocked(false); }
    HighResTimerGuard(const HighResTimerGuard&) = delete;
    HighResTimerGuard& operator=(const HighResTimerGuard&) = delete;

    void updateActivePads(int activePads) {
        std::lock_guard<std::mutex> lk(mtx_);
        activePads_ = activePads;
        setActiveLocked(activePads_ > 0 || screenActive_);
    }

    void updateScreenActive(bool screenActive) {
        std::lock_guard<std::mutex> lk(mtx_);
        screenActive_ = screenActive;
        setActiveLocked(activePads_ > 0 || screenActive_);
    }

  private:
    void setActiveLocked(bool want) {
        if (want == active_) return;
        if (want) {
            if (timeBeginPeriod(1) != TIMERR_NOERROR) return;
        } else {
            timeEndPeriod(1);
        }
        active_ = want;
    }

    std::mutex mtx_;
    int activePads_ = 0;
    bool screenActive_ = false;
    bool active_ = false;
};

void addrChangeWatcherThread() {
    ScopedThreadRole role(ThreadRole::Background);
    while (g_appRunning.load(std::memory_order_relaxed)) {
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ov.hEvent == nullptr) {
            if (g_addrWatcherStopEvent != nullptr) {
                WaitForSingleObject(g_addrWatcherStopEvent, 2000);
            } else {
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
            continue;
        }
        HANDLE h = nullptr;
        DWORD ret = NotifyAddrChange(&h, &ov);
        if (ret != NO_ERROR && ret != ERROR_IO_PENDING) {
            CloseHandle(ov.hEvent);
            if (g_addrWatcherStopEvent != nullptr) {
                WaitForSingleObject(g_addrWatcherStopEvent, 2000);
            } else {
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
            continue;
        }
        bool signaled = false;
        if (g_addrWatcherStopEvent != nullptr) {
            const HANDLE handles[2] = {ov.hEvent, g_addrWatcherStopEvent};
            const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            signaled = (wait == WAIT_OBJECT_0);
        } else {
            while (g_appRunning.load(std::memory_order_relaxed)) {
                if (WaitForSingleObject(ov.hEvent, 500) == WAIT_OBJECT_0) {
                    signaled = true;
                    break;
                }
            }
        }
        if (!signaled) CancelIPChangeNotify(&ov);
        CloseHandle(ov.hEvent);
        if (signaled && g_appRunning.load(std::memory_order_relaxed)) requestMdnsRejoin();
    }
}

// `/crash-test`: arm crash reporting from the config and crash on purpose, so
// the pipeline can be proven end to end on a machine (see CONTRIBUTING). True
// when the command line asked for it.
bool crashForTestIfAsked(const std::string& cmd) {
    lifecycle::CrashTestKind kind = lifecycle::CrashTestKind::Exception;
    if (!lifecycle::parseCrashTestSwitch(cmd, kind)) return false;
    const Config cfg = loadConfig();
    crash::init(cfg.crashReporting, lifecycle::sentryDir() + "\\crash-test");
    lifecycle::rearmCrashFilterChain();
    lifecycle::crashForTest(kind);
    return true;
}

// A toast button launched us with a satellite-pair: URI. Forward it to the
// already-running instance (which holds the pairing registry); a deep link
// must never start a second copy. True when the command line carried one.
bool forwardPairUri(const std::string& cmd) {
    const auto at = cmd.find("satellite-pair:");
    if (at == std::string::npos) return false;
    std::string uri = cmd.substr(at);
    while (!uri.empty() && (uri.back() == '"' || uri.back() == ' ')) uri.pop_back();
    HWND running = FindWindowW(L"ControllerForwardTray", nullptr);
    if (running != nullptr) {
        COPYDATASTRUCT cds{};
        cds.dwData = PAIR_URI_COPYDATA;
        cds.cbData = static_cast<DWORD>(uri.size() + 1);
        cds.lpData = const_cast<char*>(uri.c_str());
        SendMessageW(running, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
    }
    return true;
}

// AppUserModelID must be set before any HWND/tray icon, or taskbar/toast/
// jump-list grouping falls back to "satellite.exe". The COM apartment is
// required by the jump-list registration, and common controls by
// TaskDialogIndirect; both early, so a failed libsodium init can use the
// modern dialog rather than MessageBox.
HRESULT initShellIntegration() {
    const HRESULT hrCoInit =
        CoInitializeEx(nullptr, static_cast<DWORD>(COINIT_APARTMENTTHREADED) |
                                    static_cast<DWORD>(COINIT_DISABLE_OLE1DDE));
    if (FAILED(hrCoInit)) {
        logMsg(LogLevel::WARN, "startup",
               "CoInitializeEx failed; jump list and toasts may be unavailable");
    }
    shell_integration::registerAppUserModelID();
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    if (InitCommonControlsEx(&icc) == 0) {
        logMsg(LogLevel::WARN, "startup",
               "InitCommonControlsEx failed; dialogs may render plainly");
    }
    return hrCoInit;
}

// httplib requires Winsock up globally.
bool startWinsock() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) return true;
    showFatalError(L"Satellite", L"Network stack failed to initialize",
                   L"Windows Sockets (Winsock) could not start, so Satellite cannot reach "
                   L"your devices.\n\nTry restarting Windows; if the problem persists, file an "
                   L"issue at https://github.com/TinkerNorth/satellite/issues.");
    return false;
}

bool startCrypto() {
    if (sodiumInit()) return true;
    showFatalError(L"Satellite", L"Cryptography library failed to initialize",
                   L"libsodium could not start. Satellite cannot run without it.\n\n"
                   L"Try reinstalling Satellite; if the problem persists, file an issue at "
                   L"https://github.com/TinkerNorth/satellite/issues.");
    return false;
}

static bool g_installDefaultsApplied = false;

// On first run (no JSON yet) seed autostart from the registry so the
// installer's task selection survives; the JSON is authoritative after that.
Config loadConfigSeedingAutostart() {
    bool firstRun = false;
    {
        std::ifstream probe(configPath());
        firstRun = !probe.is_open();
    }
    Config cfg = loadConfig();
    if (firstRun) cfg.autoStart = getAutoStart();
    return cfg;
}

bool applyInstallerChoices(Config& cfg, const satellite::InstallDefaults& defaults) {
    g_installDefaultsApplied = satellite::applyInstallDefaults(cfg, defaults);
    return g_installDefaultsApplied;
}

void createConfigStore(ILogPort& log) {
    g_configStore = std::make_unique<ConfigStore>(loadConfigSeedingAutostart(), saveConfig, &log);
    const satellite::InstallDefaults defaults = installdefaults::readInstallDefaults();
    g_configStore->update(
        [&defaults](Config& cfg) { return applyInstallerChoices(cfg, defaults); });
}

struct UpdateToastGate {
    std::mutex mtx;
    satellite::tray::UpdateToastState state;
};

void onUpdateStatus(UpdateToastGate& gate, const UpdateStatusSnapshot& snap) {
    bool due = false;
    {
        std::lock_guard<std::mutex> lk(gate.mtx);
        due = satellite::tray::updateToastDue(gate.state, snap);
    }
    if (due) { notifyUpdateAvailableWindows(snap.info.version); }
    updateTrayTooltip();
}

// Hidden top-level window (never shown, WS_EX_TOOLWINDOW): top-level is
// what makes WM_QUERYENDSESSION reach us, since a message-only window is
// excluded from broadcasts. Class name is the literal Explorer/another
// instance uses to find us (see acquireSingleInstance / protocol forward).
// `trayServices` rides in as the creation parameter for the tray menu items.
HWND createTrayWindow(HINSTANCE hInst, TrayServices& trayServices) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"ControllerForwardTray";
    RegisterClassW(&wc);
    return CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Satellite", WS_OVERLAPPED, 0, 0, 0,
                           0, nullptr, nullptr, hInst, &trayServices);
}

// The service's threads, joined in the order they were started.
struct Workers {
    std::thread recv;
    std::thread admin;
    std::thread client;
    std::thread disc;
    std::thread mdns;
    std::thread addr;
};

Workers startWorkers(SessionService& svc, ClientAdapter& clientAdapter, HttpServers& servers,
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
    w.addr = std::thread(addrChangeWatcherThread);
    return w;
}

void joinWorkers(Workers& w) {
    w.recv.join();
    w.admin.join();
    if (w.client.joinable()) w.client.join();
    w.disc.join();
    w.mdns.join();
    w.addr.join();
}

void runMessageLoop() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) != 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// The updater stops before the http thread is joined so its SSE-broadcast
// callback can't fire into a torn-down server.
void stopServers(HttpServers& servers, UpdateService& updateService) {
    wakeReceiver();
    wakeDiscovery();
    wakeMdnsResponder();
    if (g_addrWatcherStopEvent != nullptr) SetEvent(g_addrWatcherStopEvent);
    stopHttpServers(servers);
    updateService.stop();
}

} // namespace

// Long on purpose: the composition root. Every collaborator lives on this
// stack in the order it must be constructed, and the shutdown below mirrors
// that order; a helper per step would move the lifetimes out of sight.
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR lpCmdLine, int) {
    // Pre-init hardening: must run before any LoadLibrary/file I/O.
    lifecycle::hardenDllSearchPath();
    lifecycle::applyRuntimeMitigations();
    lifecycle::installCrashHandler();
    lifecycle::installTerminateHandler();
    ScopedThreadRole role(ThreadRole::Gui);

    const std::string cmd = lpCmdLine != nullptr ? lpCmdLine : "";
    if (crashForTestIfAsked(cmd)) return 3;

    lifecycle::registerForRestart();
    if (forwardPairUri(cmd)) return 0;

    // One Satellite per session (a second copy would fight over ports): a launch
    // that finds one taps its window, which opens the dashboard, and exits; one
    // that finds a Satellite on its way out waits for it to exit, then starts.
    if (!lifecycle::acquireSingleInstance(APP_TITLE)) return 0;

    const HRESULT hrCoInit = initShellIntegration();
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS); // low-latency input forwarding
    if (!startWinsock()) return 1;
    if (!startCrypto()) return 1;

    LogAdapter logAdapter;
    createConfigStore(logAdapter);

    // Crash reporting arms here rather than beside installCrashHandler(),
    // because it needs the operator's opt-in and that only exists once the
    // config has been read. Sentry installs its own top-level filter, so
    // satellite's goes back on top afterwards and chains to it.
    crash::init(g_configStore->current()->crashReporting, lifecycle::sentryDir());
    lifecycle::rearmCrashFilterChain();

    // Constructive only: writes HKCU\Run when autostart is on, never deletes,
    // so a portable build can't wipe an installed copy's Run entry.
    lifecycle::reconcileAutoStart();

    // Mirror logMsg() to a rolling file; the in-memory ring alone evaporates
    // before the user can report a crash.
    lifecycle::startFileLogger(lifecycle::logDir());
    if (g_installDefaultsApplied) {
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        logMsg(LogLevel::INFO, "config",
               std::string("Applied the installer's privacy choices: update check ") +
                   (cfg->autoCheck ? "on" : "off") + ", crash reports " +
                   (cfg->crashReporting ? "on" : "off"));
    }
    const bool uiAccess = uiaccess::tokenHasUiAccess();
    g_uiAccess.store(uiAccess);
    logMsg(LogLevel::INFO, "pointer",
           uiaccess::describePointerInjection(uiAccess, uiaccess::tokenIntegrityRid()));

    // Session keys are derived via HKDF (net/session_crypto), injected so the
    // core stays libsodium-free. Both Windows backends sit behind one mux:
    // ViGEm preferred (kernel path) for the identities it materializes,
    // HIDMaestro for the rest and as the fallback when ViGEmBus is absent.
    ViGEmAdapter vigemAdapter;
    satellite::hidmaestro::HelperClient hmProvisioner(&logAdapter);
    satellite::hidmaestro::connectBrokerWhenDriverInstalled(&hmProvisioner);
    hmProvisioner.connectBrokerInBackground();
    // Windows ranks a newly arrived endpoint above every device the user has
    // ever chosen, so materializing the pad hands it the whole desktop's audio.
    // Declared BEFORE the adapter that borrows it, so it is still alive while
    // that adapter tears down; joins its worker on the way out.
    satellite::audioguard::PlugGuardRunner audioDefaultGuard(keepDefaultAudioDevice);
    HidMaestroAdapter hidMaestroAdapter(hmProvisioner, logAdapter, controllerAudioEnabled);
    hidMaestroAdapter.setCompositePlugHooks(
        [&audioDefaultGuard] { audioDefaultGuard.beforeCompositePlug(); },
        [&audioDefaultGuard] { audioDefaultGuard.afterCompositePlug(); });
    satellite::GamepadMux gamepadMux({&vigemAdapter, &hidMaestroAdapter});
    g_pointerInjectDiagnostic = [](const std::string& detail) {
        logMsg(LogLevel::WARN, "pointer", detail);
    };
    ClientAdapter clientAdapter;
    satellite::screen::ScreenEpoch screenEpoch(screenEpochStart());
    // Controller audio's Opus codec, injected for the same reason as the key
    // deriver above: the core owns the stream shapes, not the library that
    // codes them. Stateless and scoped to main, so it outlives the service.
    satellite::audio::OpusCodecFactory audioCodecs;
    HighResTimerGuard highResTimer;
    SessionService svc(gamepadMux, clientAdapter, logAdapter, deriveSessionKey, &audioCodecs,
                       processbarrier::flushWriteBuffers);
    svc.setKeyDeriverEx(deriveSessionKeyEx);
    svc.setAudioPolicy(audioPolicyFromConfig);
    svc.setMousePolicy(mouseControlAllowedFromConfig);
    svc.setKeyboardPolicy(keyboardControlAllowedFromConfig);
    svc.setClipboardPolicy(clipboardSyncAllowedFromConfig);
    auto castMedia = std::make_shared<satellite::cast::CastMediaBridge>();
    const satellite::screen::ScreenHostPorts screenPorts =
        satellite::screen::ScreenHostPorts::forThisRun(
            satellite::cast::castPort(SATELLITE_VERSION, castMedia), &logAdapter);
    satellite::screen::ScreenWaits screenWaits;
    screenWaits.launcherHandoffGrace =
        std::chrono::microseconds(satellite::screen::LAUNCHER_HANDOFF_GRACE_US);
    satellite::screen::ScreenService screen(
        screenPorts.refs(), screenSettingsFromConfig(), svc, screenEpoch, logAdapter,
        satellite::screen::fastestGfKernel().multiplyAdd, screenWaits, castMedia);
    satellite::win::WinClipboardBridge clipboardBridge;
    clipboardBridge.start();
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
    svc.setBackendFailureCallback(invalidateBackendStatusCache);
    svc.setActivePadsCallback([&highResTimer](int activePads) {
        highResTimer.updateActivePads(activePads);
        updateTrayTooltip();
    });
    setListeningStateCallback(updateTrayTooltip);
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
        updateTrayTooltip();
    });

    // OTA updater. Owner/repo are baked in (forking means changing this line).
    WindowsUpdaterAdapter updaterAdapter("TinkerNorth", "satellite");
    UpdateToastGate updateToastGate;
    UpdateService updateService(updaterAdapter, logAdapter, *g_configStore);
    updateService.setStatusCallback([&updateToastGate](const UpdateStatusSnapshot& snap) {
        onUpdateStatus(updateToastGate, snap);
    });

    g_webDir = getExeDir() + "\\web";
    satellite::tray::TrayScreen trayScreen(
        screen, satellite::tray::loadScreenWords(g_webDir, systemLanguages(),
                                                 satellite::tray::MenuCase::Sentence));
    TrayServices trayServices{updateService, svc, trayScreen};
    g_hwnd = createTrayWindow(hInst, trayServices);
    HPOWERNOTIFY powerNotify =
        RegisterSuspendResumeNotification(g_hwnd, DEVICE_NOTIFY_WINDOW_HANDLE);
    addTrayIcon(g_hwnd);

    // Reverse-pairing: when a dish submits a request, raise a native toast +
    // Accept/Reject dialog so the operator never has to open the web UI.
    setPairRequestListener(notifyPairRequestWindows);
    setPairChangeListener(updateTrayTooltip);
    // satellite-pair: scheme lets the toast's Accept/Reject route back here.
    registerPairProtocol();
    // Jump list must come after AUMID + COM init; CommitList is idempotent.
    shell_integration::refreshJumpList();

    updateService.start(); // spawns worker + timer threads internally

    ControllerDbAdapter controllerDbAdapter(g_webDir + "\\controllers\\v1",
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
    screen.setChangeCallback([&highResTimer, &screen] {
        highResTimer.updateScreenActive(screen.hasActiveMedia());
        notifyScreenChangedWindows();
    });
    screen.start();
    if (const auto gsCfg = g_configStore->current(); gsCfg->gamestreamHost) {
        gamestreamHost.start(static_cast<uint16_t>(gsCfg->gamestreamHttpPort),
                             gsCfg->gamestreamAllowDoubleRefresh);
    }
    openClientServer(servers);
    g_addrWatcherStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Workers workers = startWorkers(svc, clientAdapter, servers, services);

    runMessageLoop();

    logMsg(LogLevel::INFO, "app", "Shutting down");
    g_appRunning = false;
    if (powerNotify != nullptr) UnregisterSuspendResumeNotification(powerNotify);
    stopServers(servers, updateService);
    joinWorkers(workers);
    gamestreamHost.stop();
    screen.stop();
    if (g_addrWatcherStopEvent != nullptr) {
        CloseHandle(g_addrWatcherStopEvent);
        g_addrWatcherStopEvent = nullptr;
    }
    controllerDb.stop();
    svc.closeAllSessions();
    lifecycle::stopFileLogger();

    // Flush before the process winds down; a pending envelope is lost if the
    // transport never gets to run.
    crash::shutdown();

    removeTrayIcon();
    g_configStore->stop();
    WSACleanup();
    if (SUCCEEDED(hrCoInit)) CoUninitialize();
    return 0;
}
