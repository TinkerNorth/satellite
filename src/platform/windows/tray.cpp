// SPDX-License-Identifier: LGPL-3.0-or-later
#include "tray.h"
#include "tray_icon.h"
#include "app_lifecycle.h"
#include "config.h"
#include "resource.h"
#include "shell_integration.h"
#include "core/config_effects.h"
#include "core/gamepad_backend.h"
#include "core/session_service.h"
#include "core/tray_status.h"
#include "core/update_service.h"
#include "tray_menu.h"
#include "net/mdns_responder.h"
#include "net/pairing.h"
#include "net/pairing_service.h"
#include "single_instance.h"
#include "toast.h"
#include "ui_access.h"

#include <strsafe.h>

#include <algorithm>
#include <chrono>
#include <commctrl.h>
#include <mutex>
#include <string>

// A second launch's tap (lifecycle::WM_SECOND_INSTANCE) is answered at once, so
// it knows this Satellite took its click, and the web UI opens after, off it.
static const UINT WM_OPEN_DASHBOARD = WM_USER + 102;
static const UINT WM_UPDATE_NOTIFY = WM_USER + 103;
static const UINT WM_PAIR_REVIEW = WM_USER + 104;
static const UINT WM_OPEN_SETTINGS = WM_USER + 105;
// What a device shows or plays changed. Any thread posts it; the GUI thread asks what.
static const UINT WM_SCREEN_CHANGED = WM_USER + 106;

// index to deviceId for tray-menu pairing items. GUI-thread only; no lock.
static std::vector<std::string> g_menuPairIds;
static std::vector<std::string> g_menuCastTargets;
// deviceIds (empty = open dashboard) queued from WM_COPYDATA body-clicks. GUI-thread only.
static std::vector<std::string> g_reviewPairQueue;

// Requests arrive on the HTTP/update threads but WinRT toasts (+ COM) must run
// on the COM-initialised GUI thread, so queue and post a wake message.
static const UINT WM_PAIR_NOTIFY = WM_USER + 101;
static std::mutex g_incomingMtx;
// A vector, whose empty construction cannot throw before main (a deque's can).
static std::vector<std::string> g_incoming;

static std::mutex g_updateNotifyMtx;
static std::vector<std::string> g_pendingUpdateVersions;

using satellite::tray::toWide;

// The TrayServices createTrayWindow passed as the creation parameter, kept
// with the window at WM_NCCREATE; it outlives the message loop.
static void keepTrayServices(HWND hwnd, LPARAM lp) {
    const auto* const create = reinterpret_cast<const CREATESTRUCTW*>(lp);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
}

static TrayServices& trayServices(HWND hwnd) {
    return *reinterpret_cast<TrayServices*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

static UpdateService& trayUpdates(HWND hwnd) { return trayServices(hwnd).updates; }

static satellite::tray::TrayStatusInput currentTrayStatus(const TrayServices& services) {
    satellite::tray::TrayStatusInput in;
    in.listening = g_listening.load(std::memory_order_relaxed);
    in.activeControllers = services.sessions.totalActiveControllers();
    in.maxControllers = MAX_BACKEND_CONTROLLERS;
    if (g_configStore) {
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        in.udpPort = cfg->udpPort;
        in.screenPort = cfg->screenPort;
        in.clientPort = DEFAULT_CLIENT_PORT;
        in.webPort = cfg->webPort;
    }
    in.screenRows = services.screen.tooltipRows();
    in.physicalMonitorsBlanked = services.screen.physicalMonitorsBlanked();
    in.pendingPairRequests = pendingPairRequests().size();
    const UpdateStatusSnapshot upd = services.updates.snapshot();
    in.updateReady = (upd.state == UpdateState::Downloaded && upd.info.available);
    return in;
}

void addTrayIcon(HWND hwnd) {
    const UINT taskbarCreated = trayicon::taskbarCreatedMessage();
    if (uiaccess::tokenHasUiAccess()) {
        for (const UINT msg : {taskbarCreated, WM_TRAYICON, lifecycle::WM_SECOND_INSTANCE}) {
            ChangeWindowMessageFilterEx(hwnd, msg, MSGFLT_ALLOW, nullptr);
        }
    }
    trayicon::setStatusProvider([hwnd]() { return currentTrayStatus(trayServices(hwnd)); });
    // Event-driven in production (0 ms timer): state changes push WM_REFRESH,
    // and trayicon arms a temporary timer only while a pair request is pending.
    trayicon::add(hwnd, 0);
}

void removeTrayIcon() { trayicon::remove(); }

void updateTrayTooltip() { trayicon::requestRefresh(); }

// One entry per pending dish, labelled for the operator; the index-to-deviceId
// map is snapshotted so WM_COMMAND can resolve the click.
static void appendPairRequestItems(HMENU menu) {
    const auto pairReqs = pendingPairRequests();
    g_menuPairIds.clear();
    for (size_t i = 0; i < pairReqs.size(); i++) {
        const auto& r = pairReqs[i];
        const std::wstring label = L"Pairing: " +
                                   toWide(r.deviceName.empty() ? r.clientIP : r.deviceName) +
                                   L" (" + toWide(r.clientIP) + L")\u2026";
        AppendMenuW(menu, MF_STRING, IDM_PAIR_REVIEW_BASE + static_cast<UINT>(i), label.c_str());
        g_menuPairIds.push_back(r.deviceId);
    }
    if (!g_menuPairIds.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
}

void notifyScreenChangedWindows() {
    if (g_hwnd != nullptr) PostMessageW(g_hwnd, WM_SCREEN_CHANGED, 0, 0);
}

// Reads what the devices have now, and says what began since the last time.
static void refreshScreen(HWND hwnd) {
    for (const satellite::tray::ScreenNotice& notice : trayServices(hwnd).screen.refresh()) {
        if (!showScreenToast(notice.text)) shell_integration::showToast("", notice.text);
    }
    updateTrayTooltip();
}

// Rebuilt each open so the label reflects the current update state.
static void appendUpdateItem(HWND hwnd, HMENU menu) {
    const UpdateStatusSnapshot snap = trayUpdates(hwnd).snapshot();
    const satellite::tray::UpdateMenuItem item = satellite::tray::updateMenuItemFor(
        snap.state, snap.info.available, toWide(snap.info.version));
    AppendMenuW(menu, item.flags, item.id, item.label.c_str());
}

void showTrayMenu(HWND hwnd) {
    POINT pt{};
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();

    refreshScreen(hwnd);
    const satellite::tray::TrayScreen& screen = trayServices(hwnd).screen;
    const satellite::tray::TrayStatusInput status = currentTrayStatus(trayServices(hwnd));
    const std::wstring statusLabel = toWide(satellite::tray::formatTrayStatusLine(status));
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, statusLabel.c_str());
    satellite::tray::appendScreenItems(menu, screen.rows(), screen.stopItem(),
                                       screen.restoreDisplaysItem());
    if (screen.activeStreamCount() > 1U) {
        const std::wstring multiRow =
            toWide("Active streams: " + std::to_string(screen.activeStreamCount()));
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, multiRow.c_str());
    }
    g_menuCastTargets.clear();
    const auto castTargets = screen.castTargets();
    if (!castTargets.empty()) {
        HMENU castMenu = CreatePopupMenu();
        UINT idx = 0U;
        for (const auto& t : castTargets) {
            g_menuCastTargets.push_back(t.targetId);
            const std::string lbl =
                t.nativeDishOnline ? (t.name + " (Dish app available)") : t.name;
            AppendMenuW(castMenu, MF_STRING, IDM_CAST_TARGET_BASE + idx,
                        satellite::tray::menuText(lbl).c_str());
            ++idx;
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(castMenu), L"Show on TV");
    }
    if (screen.castActive()) {
        AppendMenuW(menu, MF_STRING, IDM_TOGGLE_CAST_OVERLAY, L"Toggle TV Stats");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    appendPairRequestItems(menu);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_UI, L"Open Dashboard");
    const std::shared_ptr<const Config> cfg = g_configStore->current();
    const bool allowKm = cfg->allowMouseControl || cfg->allowKeyboardControl;
    const UINT mouseFlags = MF_STRING | (allowKm ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(menu, mouseFlags, IDM_ALLOW_MOUSE_CONTROL, L"Allow keyboard and mouse control");
    satellite::tray::appendScreenSwitch(menu, screen.switchLabel(), screen.switchWorks(),
                                        screen.switchOn());
    const UINT autoStartFlags = MF_STRING | (cfg->autoStart ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(menu, autoStartFlags, IDM_AUTO_START, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    appendUpdateItem(hwnd, menu);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_REPORT_PROBLEM, L"Diagnostics");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_LOGS, L"Open Logs Folder");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_DONATE, L"Support Dish");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    // Required or the menu fails to dismiss on click-outside (Win32 footgun).
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

static void openUrl(const wchar_t* url) {
    ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
}

static std::wstring webUiUrl(const wchar_t* path = L"") {
    const int webPort = g_configStore->current()->webPort;
    wchar_t buf[128]{};
    StringCchPrintfW(buf, ARRAYSIZE(buf), L"http://localhost:%d%s", webPort, path);
    return {buf};
}

// deviceIds awaiting a balloon click queue here (the toast carries no payload).
static std::mutex g_pairQueueMtx;
static std::vector<std::string> g_pendingPrompts;

// Accept/reject dialog for one request. The auth is the operator's visual match
// of the displayed PIN against the device (see net/pairing.h).
static void showPairingDialogWindows(HWND hwnd, const std::string& deviceId) {
    std::string name, ip, pin;
    int secs = 0;
    // Re-snapshot at click time: the request may have expired or been handled
    // from the dashboard since the toast.
    if (!pairRequestSnapshot(deviceId, name, ip, pin, secs)) {
        updateTrayTooltip();
        return;
    }

    const std::wstring wInstr =
        toWide((name.empty() ? std::string("A device") : name) + " wants to pair");
    const std::wstring wContent =
        toWide("From " + ip + "\n\nPIN on the device:  " + pin +
               "\n\nConfirm this matches the PIN shown on the device, then choose Accept.");

    const int kAccept = 1001;
    const int kDecline = 1002;
    const TASKDIALOG_BUTTON buttons[] = {{kAccept, L"Accept"}, {kDecline, L"Decline"}};
    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.hwndParent = hwnd;
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
    cfg.pszWindowTitle = L"Satellite: pairing request";
    cfg.pszMainIcon = TD_INFORMATION_ICON;
    cfg.pszMainInstruction = wInstr.c_str();
    cfg.pszContent = wContent.c_str();
    cfg.cButtons = ARRAYSIZE(buttons);
    cfg.pButtons = buttons;
    cfg.nDefaultButton = kDecline; // safe default if the operator just hits Enter

    int pressed = 0;
    if (TaskDialogIndirect(&cfg, &pressed, nullptr, nullptr) != S_OK) return;
    if (pressed == kAccept) {
        if (!confirmPairing(deviceId)) {
            shell_integration::showToast("Pairing not completed",
                                         "That request expired before you accepted it. Ask the "
                                         "device to tap Pair again.");
        }
    } else if (pressed == kDecline) {
        declinePairing(deviceId);
    }
    updateTrayTooltip();
    // Esc/cancel: leave it pending; the dashboard or the TTL handles it.
}

// pairing.cpp listener (registered from main). Fires on the HTTP thread; the
// WinRT toast must be raised on the COM-initialised GUI thread, so hand off via
// the queue and wake the message loop.
void notifyPairRequestWindows(const std::string& deviceId) {
    {
        std::lock_guard<std::mutex> lk(g_incomingMtx);
        g_incoming.push_back(deviceId);
    }
    if (g_hwnd != nullptr) PostMessageW(g_hwnd, WM_PAIR_NOTIFY, 0, 0);
}

void notifyUpdateAvailableWindows(const std::string& version) {
    {
        std::lock_guard<std::mutex> lk(g_updateNotifyMtx);
        g_pendingUpdateVersions.push_back(version);
    }
    if (g_hwnd != nullptr) PostMessageW(g_hwnd, WM_UPDATE_NOTIFY, 0, 0);
}

static void openDashboard() { openUrl(webUiUrl(L"/dashboard").c_str()); }
static void openSettings() { openUrl(webUiUrl(L"/settings").c_str()); }
static void openDiagnostics() { openUrl(webUiUrl(L"/diagnostics").c_str()); }

static void openLogsFolder() {
    const std::string dir = lifecycle::logDir();
    if (dir.empty()) return;
    const std::wstring wd = toWide(dir);
    ShellExecuteW(nullptr, L"open", wd.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// A queued prompt means the clicked toast was a pairing request; else a staged
// update goes to settings, otherwise the dashboard.
static void onBalloonClick(HWND hwnd) {
    std::vector<std::string> todo;
    {
        std::lock_guard<std::mutex> lk(g_pairQueueMtx);
        todo.swap(g_pendingPrompts);
    }
    if (!todo.empty()) {
        for (const auto& id : todo) showPairingDialogWindows(hwnd, id);
        return;
    }
    if (trayUpdates(hwnd).snapshot().info.available) {
        openSettings();
        return;
    }
    openDashboard();
}

// v4: event is LOWORD(lp), not the whole lp (v3); comparing the whole lp
// against WM_LBUTTONDBLCLK never matches under v4.
static void onTrayIconEvent(HWND hwnd, UINT event) {
    if (event == WM_LBUTTONDBLCLK || event == NIN_KEYSELECT) {
        openDashboard();
    } else if (event == WM_CONTEXTMENU || event == WM_RBUTTONUP) {
        showTrayMenu(hwnd);
    } else if (event == NIN_BALLOONUSERCLICK) {
        onBalloonClick(hwnd);
    }
}

// A protocol-activated toast button or body click launched a second process
// that forwarded the satellite-pair: URI here.
static void onCopyData(HWND hwnd, const COPYDATASTRUCT* cds) {
    if (cds == nullptr || cds->dwData != PAIR_URI_COPYDATA || cds->lpData == nullptr) return;
    const size_t n = cds->cbData > 0 ? cds->cbData - 1 : 0;
    const std::string uri(static_cast<const char*>(cds->lpData), n);
    handlePairProtocolUri(uri, PairUriCallbacks{
                                   [hwnd](const std::string& deviceId) {
                                       g_reviewPairQueue.push_back(deviceId);
                                       PostMessageW(hwnd, WM_PAIR_REVIEW, 0, 0);
                                   },
                                   [hwnd]() { PostMessageW(hwnd, WM_OPEN_SETTINGS, 0, 0); },
                               });
    updateTrayTooltip();
}

static void onPairReview(HWND hwnd) {
    std::vector<std::string> todo;
    todo.swap(g_reviewPairQueue);
    for (const std::string& id : todo) {
        if (!id.empty()) {
            std::string name, ip, pin;
            int secs = 0;
            if (pairRequestSnapshot(id, name, ip, pin, secs)) {
                showPairingDialogWindows(hwnd, id);
                continue;
            }
        }
        openDashboard();
    }
}

// One pairing request, announced: the actionable toast when the OS offers it,
// else a balloon whose click is handled via the g_pendingPrompts queue under
// NIN_BALLOONUSERCLICK.
static void announcePairRequest(const std::string& id) {
    std::string name, ip, pin;
    int secs = 0;
    if (!pairRequestSnapshot(id, name, ip, pin, secs)) return;
    if (showActionablePairToast(id, name, ip, pin)) return;
    {
        std::lock_guard<std::mutex> lk(g_pairQueueMtx);
        if (std::find(g_pendingPrompts.begin(), g_pendingPrompts.end(), id) ==
            g_pendingPrompts.end()) {
            g_pendingPrompts.push_back(id);
        }
    }
    shell_integration::showToast("Pairing request",
                                 (name.empty() ? std::string("A device") : name) + " (" + ip +
                                     ") wants to pair. Click to accept or decline.");
}

// Drained on the GUI thread (COM-initialised), so the WinRT toast works.
static void onPairNotify() {
    std::vector<std::string> todo;
    {
        std::lock_guard<std::mutex> lk(g_incomingMtx);
        todo.swap(g_incoming);
    }
    for (const auto& id : todo) announcePairRequest(id);
    updateTrayTooltip();
}

static void onUpdateNotify() {
    std::vector<std::string> versions;
    {
        std::lock_guard<std::mutex> lk(g_updateNotifyMtx);
        versions.swap(g_pendingUpdateVersions);
    }
    for (const std::string& ver : versions) {
        if (!showActionableUpdateToast(ver)) {
            shell_integration::showToast("Satellite update ready",
                                         "Version " + ver + " is available. Click to install.");
        }
    }
}

static void onInstallUpdate(UpdateService& updates) {
    const UpdateStatusSnapshot s = updates.snapshot();
    if (s.state == UpdateState::Downloaded) {
        updates.requestInstall();
    } else {
        updates.requestDownload();
    }
    openSettings();
}

static void onMenuCommand(HWND hwnd, UINT cmd) {
    if (cmd >= IDM_PAIR_REVIEW_BASE &&
        cmd < IDM_PAIR_REVIEW_BASE + static_cast<UINT>(g_menuPairIds.size())) {
        showPairingDialogWindows(hwnd, g_menuPairIds[cmd - IDM_PAIR_REVIEW_BASE]);
        return;
    }
    if (cmd >= IDM_CAST_TARGET_BASE &&
        cmd < IDM_CAST_TARGET_BASE + static_cast<UINT>(g_menuCastTargets.size())) {
        trayServices(hwnd).screen.startCastToTarget(g_menuCastTargets[cmd - IDM_CAST_TARGET_BASE]);
        return;
    }
    switch (cmd) {
    default:
        break;
    case IDM_TOGGLE_CAST_OVERLAY:
        trayServices(hwnd).screen.toggleCastOverlay();
        break;
    case IDM_OPEN_UI:
        openDashboard();
        break;
    case IDM_ALLOW_MOUSE_CONTROL: {
        const std::shared_ptr<const Config> next = g_configStore->update([](Config& cfg) {
            const bool nextVal = !(cfg.allowMouseControl || cfg.allowKeyboardControl);
            cfg.allowMouseControl = nextVal;
            cfg.allowKeyboardControl = nextVal;
            return true;
        });
        trayServices(hwnd).sessions.notifyMousePolicyChanged();
        trayServices(hwnd).sessions.setAllowKeyboardControl(next->allowKeyboardControl);
        logMsg(LogLevel::INFO, "tray",
               std::string("Allow keyboard and mouse control set to ") +
                   (next->allowMouseControl ? "on" : "off"));
        break;
    }
    case IDM_ALLOW_SCREEN: {
        const std::shared_ptr<const Config> next = g_configStore->update([](Config& cfg) {
            cfg.allowScreen = !cfg.allowScreen;
            return true;
        });
        trayServices(hwnd).sessions.notifyScreenPolicyChanged();
        logMsg(LogLevel::INFO, "tray",
               std::string("Allow screen and sound set to ") + (next->allowScreen ? "on" : "off"));
        break;
    }
    case IDM_STOP_SCREEN:
        logMsg(LogLevel::INFO, "tray", "The operator stopped the picture and the sound");
        trayServices(hwnd).screen.stopEverything();
        break;
    case IDM_RESTORE_DISPLAYS:
        if (g_configStore) {
            g_configStore->update([](Config& cfg) {
                if (!cfg.screenBlankPhysicalMonitors) return false;
                cfg.screenBlankPhysicalMonitors = false;
                return true;
            });
        }
        logMsg(LogLevel::INFO, "tray", "The operator restored physical displays");
        trayServices(hwnd).screen.restorePhysicalDisplays();
        refreshScreen(hwnd);
        break;
    case IDM_AUTO_START: {
        const std::shared_ptr<const Config> next = g_configStore->update([](Config& cfg) {
            cfg.autoStart = !cfg.autoStart;
            return true;
        });
        trayServices(hwnd).effects.apply(*g_configStore);
        logMsg(LogLevel::INFO, "tray",
               std::string("Start with Windows set to ") + (next->autoStart ? "on" : "off"));
        break;
    }
    case IDM_DONATE:
        openUrl(webUiUrl(L"/support").c_str());
        break;
    case IDM_OPEN_LOGS:
        openLogsFolder();
        break;
    case IDM_REPORT_PROBLEM:
        openDiagnostics();
        break;
    case IDM_CHECK_UPDATES:
        trayUpdates(hwnd).requestCheck(/*userInitiated=*/true);
        openSettings();
        break;
    case IDM_INSTALL_UPDATE:
        onInstallUpdate(trayUpdates(hwnd));
        break;
    case IDM_EXIT:
        PostQuitMessage(0);
        break;
    }
}

// Restart Manager (installer CloseApplications) and system shutdown go
// through here; replying TRUE to WM_QUERYENDSESSION then exiting on
// WM_ENDSESSION lets the config flush run.
static void onEndSession(WPARAM wp, LPARAM lp) {
    if (wp == 0U) return;
    logMsg(LogLevel::INFO, "app",
           (static_cast<ULONG_PTR>(lp) & static_cast<ULONG_PTR>(ENDSESSION_CLOSEAPP)) != 0U
               ? "Shutting down: Restart Manager close request"
               : "Shutting down: session ending");
    lifecycle::flushFileLog(lifecycle::kLogFlushTimeoutMs);
    g_appRunning = false;
    removeTrayIcon();
    const bool saved =
        g_configStore->flush(std::chrono::milliseconds(lifecycle::kLogFlushTimeoutMs));
    if (!saved) {
        logMsg(LogLevel::WARN, "app", "The configuration was not saved before the session ended");
    }
    PostQuitMessage(0);
}

// One handler per message; this is the table.
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LRESULT handled = 0;
    if (trayicon::handleMessage(hwnd, msg, wp, lp, handled)) return handled;
    switch (msg) {
    case WM_NCCREATE:
        keepTrayServices(hwnd, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_TRAYICON:
        onTrayIconEvent(hwnd, LOWORD(lp));
        return 0;
    case lifecycle::WM_SECOND_INSTANCE:
        PostMessageW(hwnd, WM_OPEN_DASHBOARD, 0, 0);
        return 0;
    case WM_OPEN_DASHBOARD:
        openDashboard();
        return 0;
    case WM_OPEN_SETTINGS:
        openSettings();
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) requestMdnsRejoin();
        return TRUE;
    case WM_DEVICECHANGE:
        invalidateBackendStatusCache();
        return TRUE;
    case WM_COPYDATA:
        onCopyData(hwnd, reinterpret_cast<const COPYDATASTRUCT*>(lp));
        return TRUE;
    case WM_PAIR_NOTIFY:
        onPairNotify();
        return 0;
    case WM_PAIR_REVIEW:
        onPairReview(hwnd);
        return 0;
    case WM_UPDATE_NOTIFY:
        onUpdateNotify();
        return 0;
    case WM_SCREEN_CHANGED:
        refreshScreen(hwnd);
        return 0;
    case WM_COMMAND:
        onMenuCommand(hwnd, LOWORD(wp));
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        onEndSession(wp, lp);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}
