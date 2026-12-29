// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/crash_adapter.h"
#include "adapters/log_adapter.h"
#include "app/audio_settings.h"
#include "app/runtime_host.h"
#include "app/screen_service.h"
#include "app_lifecycle.h"
#include "audio_endpoint_com.h"
#include "config.h"
#include "core/gamepad_backend.h"
#include "core/gamepad_mux.h"
#include "core/update_service.h"
#include "crypto.h"
#include "globals.h"
#include "hidmaestro_adapter.h"
#include "hidmaestro_helper_client.h"
#include "install_defaults_registry.h"
#include "net/mdns_responder.h"
#include "net/pairing.h"
#include "platform/windows/win_clipboard_bridge.h"
#include "pointer_inject.h"
#include "process_barrier.h"
#include "shell_integration.h"
#include "toast.h"
#include "tray.h"
#include "ui_access.h"
#include "update_toast.h"
#include "updater_adapter.h"
#include "vigem_adapter.h"

#include <commctrl.h> // TaskDialogIndirect
#include <iphlpapi.h>
#include <objbase.h>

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

void runMessageLoop() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) != 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

} // namespace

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

    if (!lifecycle::acquireSingleInstance(APP_TITLE)) return 0;

    const HRESULT hrCoInit = initShellIntegration();
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS); // low-latency input forwarding
    if (!startWinsock()) return 1;
    if (!startCrypto()) return 1;

    LogAdapter logAdapter;
    createConfigStore(logAdapter);

    crash::init(g_configStore->current()->crashReporting, lifecycle::sentryDir());
    lifecycle::rearmCrashFilterChain();
    lifecycle::reconcileAutoStart();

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

    ViGEmAdapter vigemAdapter;
    satellite::hidmaestro::HelperClient hmProvisioner(&logAdapter);
    satellite::hidmaestro::connectBrokerWhenDriverInstalled(&hmProvisioner);
    hmProvisioner.connectBrokerInBackground();
    // Declared BEFORE the adapter that borrows it, so it stays alive while that
    // adapter tears down.
    satellite::audioguard::PlugGuardRunner audioDefaultGuard(keepDefaultAudioDevice);
    HidMaestroAdapter hidMaestroAdapter(hmProvisioner, logAdapter, controllerAudioEnabled);
    hidMaestroAdapter.setCompositePlugHooks(
        [&audioDefaultGuard] { audioDefaultGuard.beforeCompositePlug(); },
        [&audioDefaultGuard] { audioDefaultGuard.afterCompositePlug(); });
    satellite::GamepadMux gamepadMux({&vigemAdapter, &hidMaestroAdapter});
    g_pointerInjectDiagnostic = [](const std::string& detail) {
        logMsg(LogLevel::WARN, "pointer", detail);
    };

    g_webDir = getExeDir() + "\\web";
    HighResTimerGuard highResTimer;
    UpdateToastGate updateToastGate;
    WindowsUpdaterAdapter updaterAdapter("TinkerNorth", "satellite");
    satellite::win::WinClipboardBridge clipboardBridge;
    clipboardBridge.start();

    satellite::app::RuntimeHostConfig hostConfig;
    hostConfig.gamepadPort = &gamepadMux;
    hostConfig.log = &logAdapter;
    hostConfig.updater = &updaterAdapter;
    hostConfig.configStore = g_configStore.get();
    hostConfig.webDir = g_webDir;
    hostConfig.processBarrier = processbarrier::flushWriteBuffers;
    hostConfig.onClipboard = [&clipboardBridge](uint32_t token, const ClipboardMessage& msg) {
        clipboardBridge.onClientClipboard(token, msg);
    };
    hostConfig.onBackendFailure = invalidateBackendStatusCache;
    hostConfig.onActivePads = [&highResTimer](int activePads) {
        highResTimer.updateActivePads(activePads);
        updateTrayTooltip();
    };
    hostConfig.onListeningStateChanged = updateTrayTooltip;
    hostConfig.onConfigChanged = updateTrayTooltip;
    hostConfig.onUpdateStatus = [&updateToastGate](const UpdateStatusSnapshot& snap) {
        onUpdateStatus(updateToastGate, snap);
    };
    satellite::app::RuntimeHost runtime(std::move(hostConfig));

    satellite::tray::TrayScreen trayScreen(
        runtime.screen(), satellite::tray::loadScreenWords(g_webDir, systemLanguages(),
                                                           satellite::tray::MenuCase::Sentence));
    TrayServices trayServices{runtime.updates(), runtime.sessions(), trayScreen};
    g_hwnd = createTrayWindow(hInst, trayServices);
    HPOWERNOTIFY powerNotify =
        RegisterSuspendResumeNotification(g_hwnd, DEVICE_NOTIFY_WINDOW_HANDLE);
    addTrayIcon(g_hwnd);

    setPairRequestListener(notifyPairRequestWindows);
    setPairChangeListener(updateTrayTooltip);
    registerPairProtocol();
    shell_integration::refreshJumpList();

    runtime.screen().setChangeCallback([&highResTimer, &screen = runtime.screen()] {
        highResTimer.updateScreenActive(screen.hasActiveMedia());
        notifyScreenChangedWindows();
    });
    runtime.start();
    g_addrWatcherStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread addrWatcher(addrChangeWatcherThread);

    runMessageLoop();

    logMsg(LogLevel::INFO, "app", "Shutting down");
    if (powerNotify != nullptr) UnregisterSuspendResumeNotification(powerNotify);
    runtime.stopTransport();
    if (g_addrWatcherStopEvent != nullptr) SetEvent(g_addrWatcherStopEvent);
    runtime.joinWorkers();
    if (addrWatcher.joinable()) addrWatcher.join();
    runtime.stopServices();
    if (g_addrWatcherStopEvent != nullptr) {
        CloseHandle(g_addrWatcherStopEvent);
        g_addrWatcherStopEvent = nullptr;
    }
    lifecycle::stopFileLogger();

    crash::shutdown();
    removeTrayIcon();
    g_configStore->stop();
    WSACleanup();
    if (SUCCEEDED(hrCoInit)) CoUninitialize();
    return 0;
}
