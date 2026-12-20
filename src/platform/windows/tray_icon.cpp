// SPDX-License-Identifier: LGPL-3.0-or-later
#include "tray_icon.h"
#include "resource.h"
#include "shell_integration.h"
#include "core/tracked_mutex.h"
#include "core/tray_status.h"

#include <strsafe.h>

#include <array>
#include <atomic>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>

namespace trayicon {

namespace {

struct Balloon {
    std::wstring title;
    std::wstring body;
};

NOTIFYICONDATAW g_nid{};
bool g_guidActive = false;
bool g_present = false;
bool g_lastLightTheme = false;
bool g_lastAttention = false;
HICON g_trayIcon = nullptr;
bool g_ownedTrayIcon = false;
std::wstring g_lastTooltip;
UINT g_taskbarCreatedMsg = 0;
UINT g_configuredRefreshMs = 0;
bool g_expiryTimerArmed = false;
std::atomic<HWND> g_owner{nullptr};
std::atomic<bool> g_refreshQueued{false};
ShellNotifyFn g_shellNotify = Shell_NotifyIconW;
StatusProviderFn g_statusProvider;

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

BOOL shellNotify(DWORD op, PNOTIFYICONDATAW data) {
    blockingRegion("tray.shell");
    return g_shellNotify(op, data);
}

// Windows 10/11 stores taskbar polarity under SystemUsesLightTheme (0 = dark
// taskbar, 1 = light taskbar). Default to dark when the key is absent so the
// white monochrome glyph remains visible on older/custom shells.
bool systemUsesLightTaskbar() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                      KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD value = 0;
    DWORD type = 0;
    DWORD size = sizeof(value);
    const LONG rc = RegQueryValueExW(key, L"SystemUsesLightTheme", nullptr, &type,
                                     reinterpret_cast<LPBYTE>(&value), &size);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS && type == REG_DWORD && value != 0;
}

void releaseOwnedTrayIcon() {
    if (g_ownedTrayIcon && g_trayIcon != nullptr) { DestroyIcon(g_trayIcon); }
    g_trayIcon = nullptr;
    g_ownedTrayIcon = false;
}

HICON loadThemedTrayIcon(bool lightTaskbar, bool attention, bool& owned) {
    owned = false;
    const HINSTANCE mod = GetModuleHandleW(nullptr);
    const int cx = GetSystemMetrics(SM_CXSMICON);
    const int cy = GetSystemMetrics(SM_CYSMICON);
    const WORD baseId =
        lightTaskbar ? static_cast<WORD>(IDI_TRAY_LIGHT) : static_cast<WORD>(IDI_TRAY_DARK);
    const WORD attentionId = lightTaskbar ? static_cast<WORD>(IDI_TRAY_LIGHT_ATTENTION)
                                          : static_cast<WORD>(IDI_TRAY_DARK_ATTENTION);
    const std::array<WORD, 3> candidates = {
        attention ? attentionId : baseId,
        baseId,
        static_cast<WORD>(IDI_APP_ICON),
    };
    for (const WORD resId : candidates) {
        auto hIcon = static_cast<HICON>(
            LoadImageW(mod, MAKEINTRESOURCEW(resId), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
        if (hIcon != nullptr) {
            owned = true;
            return hIcon;
        }
    }
    return LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
}

void swapTrayIcon(bool lightTaskbar, bool attention) {
    bool nextOwned = false;
    HICON nextIcon = loadThemedTrayIcon(lightTaskbar, attention, nextOwned);
    releaseOwnedTrayIcon();
    g_trayIcon = nextIcon;
    g_ownedTrayIcon = nextOwned;
    g_lastLightTheme = lightTaskbar;
    g_lastAttention = attention;
    g_nid.hIcon = g_trayIcon;
}

satellite::tray::TrayStatusInput currentStatus() {
    if (g_statusProvider) return g_statusProvider();
    satellite::tray::TrayStatusInput in;
    in.listening = g_listening.load(std::memory_order_relaxed);
    if (g_configStore) {
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        in.udpPort = cfg->udpPort;
        in.clientPort = DEFAULT_CLIENT_PORT;
        in.webPort = cfg->webPort;
    }
    return in;
}

std::wstring composeTooltip(const satellite::tray::TrayStatusInput& status) {
    return utf8ToWide(satellite::tray::formatTrayTooltip(status));
}

void fillIdentity(NOTIFYICONDATAW& n, HWND hwnd) {
    n.cbSize = sizeof(n);
    n.hWnd = hwnd;
    if (g_guidActive) {
        n.uFlags |= NIF_GUID;
        n.guidItem = shell_integration::kTrayIconGuid;
    } else {
        n.uID = 1;
    }
}

void registerIcon(HWND hwnd) {
    g_nid = {};
    g_guidActive = true;
    fillIdentity(g_nid, hwnd);
    g_nid.uFlags |= NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_nid.uCallbackMessage = WM_TRAYICON;

    const satellite::tray::TrayStatusInput status = currentStatus();
    swapTrayIcon(systemUsesLightTaskbar(), satellite::tray::trayNeedsAttention(status));

    g_lastTooltip = composeTooltip(status);
    StringCchCopyW(g_nid.szTip, ARRAYSIZE(g_nid.szTip), g_lastTooltip.c_str());

    if (shellNotify(NIM_ADD, &g_nid) == 0) {
        NOTIFYICONDATAW del{};
        del.cbSize = sizeof(del);
        del.uFlags = NIF_GUID;
        del.guidItem = shell_integration::kTrayIconGuid;
        shellNotify(NIM_DELETE, &del);
        if (shellNotify(NIM_ADD, &g_nid) == 0) {
            g_guidActive = false;
            g_nid.uFlags &= ~static_cast<UINT>(NIF_GUID);
            g_nid.uID = 1;
            shellNotify(NIM_ADD, &g_nid);
        }
    }

    g_nid.uVersion = NOTIFYICON_VERSION_4;
    shellNotify(NIM_SETVERSION, &g_nid);
    g_present = true;
}

void refreshIconIfNeeded(bool lightTaskbar, bool attention) {
    if (!g_present) return;
    if (lightTaskbar == g_lastLightTheme && attention == g_lastAttention) return;
    swapTrayIcon(lightTaskbar, attention);

    NOTIFYICONDATAW upd{};
    fillIdentity(upd, g_nid.hWnd);
    upd.uFlags |= NIF_ICON;
    upd.hIcon = g_trayIcon;
    shellNotify(NIM_MODIFY, &upd);
}

void refreshThemeIcon() {
    if (!g_present) return;
    refreshIconIfNeeded(systemUsesLightTaskbar(), g_lastAttention);
}

void syncPairExpiryTimer(size_t pendingPairs) {
    if (g_configuredRefreshMs != 0 || !g_present) return;
    if (pendingPairs > 0 && !g_expiryTimerArmed) {
        SetTimer(g_nid.hWnd, REFRESH_TIMER_ID, REFRESH_INTERVAL_MS, nullptr);
        g_expiryTimerArmed = true;
    } else if (pendingPairs == 0 && g_expiryTimerArmed) {
        KillTimer(g_nid.hWnd, REFRESH_TIMER_ID);
        g_expiryTimerArmed = false;
    }
}

void refreshState() {
    if (!g_present) return;
    const satellite::tray::TrayStatusInput status = currentStatus();
    std::wstring fresh = composeTooltip(status);
    if (fresh != g_lastTooltip) {
        g_lastTooltip = std::move(fresh);

        NOTIFYICONDATAW upd{};
        fillIdentity(upd, g_nid.hWnd);
        upd.uFlags |= NIF_TIP | NIF_SHOWTIP;
        StringCchCopyW(upd.szTip, ARRAYSIZE(upd.szTip), g_lastTooltip.c_str());
        shellNotify(NIM_MODIFY, &upd);

        StringCchCopyW(g_nid.szTip, ARRAYSIZE(g_nid.szTip), g_lastTooltip.c_str());
    }
    // Taskbar polarity is tracked via WM_SETTINGCHANGE; avoid polling the
    // Registry on every state refresh.
    refreshIconIfNeeded(g_lastLightTheme, satellite::tray::trayNeedsAttention(status));
    syncPairExpiryTimer(status.pendingPairRequests);
}

void showBalloonNow(const Balloon& balloon) {
    if (!g_present) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_nid.hWnd;
    nid.uFlags = NIF_INFO | NIF_GUID;
    nid.guidItem = shell_integration::kTrayIconGuid;
    nid.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_RESPECT_QUIET_TIME;

    auto hLarge = static_cast<HICON>(
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    if (hLarge != nullptr) nid.hBalloonIcon = hLarge;

    StringCchCopyW(nid.szInfoTitle, ARRAYSIZE(nid.szInfoTitle), balloon.title.c_str());
    StringCchCopyW(nid.szInfo, ARRAYSIZE(nid.szInfo), balloon.body.c_str());

    shellNotify(NIM_MODIFY, &nid);

    if (hLarge != nullptr) DestroyIcon(hLarge);
}

} // namespace

UINT taskbarCreatedMessage() {
    if (g_taskbarCreatedMsg == 0) g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    return g_taskbarCreatedMsg;
}

void setStatusProvider(StatusProviderFn provider) { g_statusProvider = std::move(provider); }

void add(HWND hwnd, UINT refreshMs) {
    taskbarCreatedMessage();
    g_configuredRefreshMs = refreshMs;
    g_expiryTimerArmed = false;
    g_refreshQueued.store(false, std::memory_order_release);
    registerIcon(hwnd);
    g_owner.store(hwnd, std::memory_order_release);
    if (refreshMs > 0) SetTimer(hwnd, REFRESH_TIMER_ID, refreshMs, nullptr);
}

void remove() {
    const HWND owner = g_owner.exchange(nullptr, std::memory_order_acq_rel);
    if (owner != nullptr && (g_configuredRefreshMs > 0 || g_expiryTimerArmed)) {
        KillTimer(owner, REFRESH_TIMER_ID);
    }
    g_configuredRefreshMs = 0;
    g_expiryTimerArmed = false;
    g_refreshQueued.store(false, std::memory_order_release);
    if (g_present) {
        g_present = false;
        shellNotify(NIM_DELETE, &g_nid);
    }
    releaseOwnedTrayIcon();
    g_lastAttention = false;
    g_statusProvider = {};
}

void requestRefresh() {
    const HWND owner = g_owner.load(std::memory_order_acquire);
    if (owner == nullptr) return;
    if (g_refreshQueued.exchange(true, std::memory_order_acq_rel)) return;
    if (PostMessageW(owner, WM_REFRESH, 0, 0) == 0) {
        g_refreshQueued.store(false, std::memory_order_release);
    }
}

void showBalloon(std::wstring title, std::wstring body) {
    const HWND owner = g_owner.load(std::memory_order_acquire);
    if (owner == nullptr) return;
    auto balloon = std::make_unique<Balloon>(Balloon{std::move(title), std::move(body)});
    // The message carries the balloon, and the WM_BALLOON handler owns it from
    // there; one the queue refused is freed here.
    const auto carried = reinterpret_cast<LPARAM>(balloon.release());
    if (PostMessageW(owner, WM_BALLOON, 0, carried) == 0) {
        delete reinterpret_cast<Balloon*>(carried);
    }
}

bool handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) {
    result = 0;
    if (g_taskbarCreatedMsg != 0 && msg == g_taskbarCreatedMsg) {
        registerIcon(hwnd);
        return true;
    }
    switch (msg) {
    case WM_SETTINGCHANGE: {
        const auto* const area = reinterpret_cast<const wchar_t*>(lp);
        if (area == nullptr || _wcsicmp(area, L"ImmersiveColorSet") == 0) { refreshThemeIcon(); }
        return false; // Let DefWindowProcW complete standard handling.
    }
    case WM_TIMER:
        if (wp != REFRESH_TIMER_ID) return false;
        refreshState();
        return true;
    case WM_REFRESH:
        g_refreshQueued.store(false, std::memory_order_release);
        refreshState();
        return true;
    case WM_BALLOON: {
        const std::unique_ptr<Balloon> balloon(reinterpret_cast<Balloon*>(lp));
        if (balloon) showBalloonNow(*balloon);
        return true;
    }
    default: // every other message is the window procedure's default
        return false;
    }
}

#ifdef SATELLITE_BUILD_TESTS
void setShellNotifyForTest(ShellNotifyFn fn) {
    g_shellNotify = fn != nullptr ? fn : Shell_NotifyIconW;
}
#endif

} // namespace trayicon
