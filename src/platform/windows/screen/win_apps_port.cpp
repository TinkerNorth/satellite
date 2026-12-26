// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_apps_port.h"

#include "core/tracked_mutex.h"

#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <set>
#include <utility>

namespace satellite::screen {

namespace {

// Coalesce bursts of WinEvent notifications before walking top-level windows.
constexpr DWORD WIN_EVENT_COALESCE_MS = 50;
constexpr int64_t WIN_EVENT_MAX_DEFER_MS = 250;
constexpr size_t MAX_LOCALIZATION_BYTES = size_t{4} * 1024 * 1024;
constexpr size_t MAX_TRACKED_PROCESSES = 4;

// Thread-local hook owner strictly scoped to each watcher thread's lifetime (no singleton).
thread_local WinAppsPort* t_watcherOwner = nullptr;

int64_t steadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string wideToUtf8(const wchar_t* s, size_t len) {
    if (s == nullptr || len == 0) return {};
    const int n =
        WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n, nullptr, nullptr);
    return out;
}

std::string wideToUtf8(const std::wstring& w) { return wideToUtf8(w.c_str(), w.size()); }

std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string normalizeBackslashes(std::string path) {
    for (char& ch : path) {
        if (ch == '/') ch = '\\';
    }
    return path;
}

bool fileExists(const std::string& path) {
    if (path.empty()) return false;
    const std::wstring w = utf8ToWide(path);
    const DWORD attrs = GetFileAttributesW(w.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U;
}

bool directoryExists(const std::string& path) {
    if (path.empty()) return false;
    const std::wstring w = utf8ToWide(path);
    const DWORD attrs = GetFileAttributesW(w.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0U;
}

std::string readRegistryString(HKEY root, const wchar_t* subkey, const wchar_t* valueName) {
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, nullptr,
                     &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type,
                     buf.data(), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    return wideToUtf8(buf);
}

std::string queryLocalAppData() {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) || raw == nullptr) {
        return {};
    }
    std::string out = wideToUtf8(raw, wcslen(raw));
    CoTaskMemFree(raw);
    return out;
}

std::string playniteExeInDir(const std::string& dir) {
    if (dir.empty()) return {};
    std::string norm = normalizeBackslashes(dir);
    while (!norm.empty() && norm.back() == '\\') norm.pop_back();
    if (norm.empty()) return {};
    const std::string full = norm + "\\" + std::string(PLAYNITE_FULLSCREEN_EXE);
    return fileExists(full) ? full : std::string();
}

std::string findPlayniteInUninstallKey(HKEY root, const wchar_t* uninstallSubkey) {
    HKEY parent = nullptr;
    if (RegOpenKeyExW(root, uninstallSubkey, 0, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE,
                      &parent) != ERROR_SUCCESS) {
        return {};
    }
    std::string foundDir;
    wchar_t subName[256] = {};
    for (DWORD index = 0;; ++index) {
        auto nameLen = static_cast<DWORD>(std::size(subName));
        const LONG rc =
            RegEnumKeyExW(parent, index, subName, &nameLen, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS) continue;

        const std::wstring fullSub = std::wstring(uninstallSubkey) + L"\\" + subName;
        const std::string displayName = readRegistryString(root, fullSub.c_str(), L"DisplayName");
        if (!asciiStartsWithCi(displayName, PLAYNITE_APP_NAME)) continue;

        const std::string installLoc =
            readRegistryString(root, fullSub.c_str(), L"InstallLocation");
        if (!playniteExeInDir(installLoc).empty()) {
            foundDir = installLoc;
            break;
        }
        const std::string displayIcon = readRegistryString(root, fullSub.c_str(), L"DisplayIcon");
        const std::string iconExe = extractWinExePathFromCommandLine(displayIcon);
        const std::string iconDir = winPathDirectory(iconExe);
        if (!playniteExeInDir(iconDir).empty()) {
            foundDir = iconDir;
            break;
        }
    }
    RegCloseKey(parent);
    return foundDir;
}

BOOL CALLBACK enumMonitorProc(HMONITOR monitor, HDC /*hdc*/, LPRECT /*clip*/, LPARAM lParam) {
    auto* monitors = reinterpret_cast<std::vector<WinMonitorInfo>*>(lParam);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) != 0) {
        WinMonitorInfo item;
        item.rect = {info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right,
                     info.rcMonitor.bottom};
        item.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0U;
        monitors->push_back(item);
    }
    return TRUE;
}

struct WindowCollectCtx {
    const std::set<uint32_t>* steamPids = nullptr;
    std::vector<WinWindowInfo>* out = nullptr;
};

BOOL CALLBACK enumWindowProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<WindowCollectCtx*>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (ctx->steamPids->find(static_cast<uint32_t>(pid)) == ctx->steamPids->end()) return TRUE;

    wchar_t classBuf[128] = {};
    const int classLen = GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
    if (classLen <= 0) return TRUE;
    const std::string className = wideToUtf8(classBuf, static_cast<size_t>(classLen));
    if (!asciiEqualCi(className, STEAM_BP_WINDOW_CLASS)) return TRUE;

    wchar_t titleBuf[256] = {};
    const int titleLen = GetWindowTextW(hwnd, titleBuf, static_cast<int>(std::size(titleBuf)));
    RECT rc{};
    GetWindowRect(hwnd, &rc);

    WinWindowInfo win;
    win.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    win.ownerPid = static_cast<uint32_t>(pid);
    win.className = className;
    if (titleLen > 0) win.title = wideToUtf8(titleBuf, static_cast<size_t>(titleLen));
    win.visible = IsWindowVisible(hwnd) != 0;
    win.rect = {rc.left, rc.top, rc.right, rc.bottom};
    ctx->out->push_back(std::move(win));
    return TRUE;
}

bool isInterestingProcessName(std::string_view exeName) noexcept {
    return asciiEqualCi(exeName, STEAM_HELPER_EXE) ||
           asciiEqualCi(exeName, PLAYNITE_FULLSCREEN_EXE) ||
           asciiEqualCi(exeName, PLAYNITE_DESKTOP_EXE);
}

std::vector<WinProcessInfo> collectInterestingProcesses() {
    std::vector<WinProcessInfo> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snap, &entry) != 0) {
        do {
            if (entry.cntThreads == 0U) continue;
            const std::string exeName = wideToUtf8(entry.szExeFile, wcslen(entry.szExeFile));
            if (!isInterestingProcessName(exeName)) continue;

            std::string fullPath = exeName;
            HANDLE proc =
                OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
            if (proc != nullptr) {
                DWORD exitCode = 0;
                if (GetExitCodeProcess(proc, &exitCode) == 0 || exitCode != STILL_ACTIVE) {
                    CloseHandle(proc);
                    continue;
                }
                wchar_t pathBuf[1024] = {};
                auto pathLen = static_cast<DWORD>(std::size(pathBuf));
                if (QueryFullProcessImageNameW(proc, 0, pathBuf, &pathLen) != 0 && pathLen > 0) {
                    fullPath = wideToUtf8(pathBuf, pathLen);
                }
                CloseHandle(proc);
            }
            out.push_back(
                WinProcessInfo{static_cast<uint32_t>(entry.th32ProcessID), std::move(fullPath)});
        } while (Process32NextW(snap, &entry) != 0);
    }
    CloseHandle(snap);
    return out;
}

bool tryOpenShellUri(const wchar_t* uri, DWORD& outError) noexcept {
    outError = 0;
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = static_cast<ULONG>(SEE_MASK_NOASYNC) | static_cast<ULONG>(SEE_MASK_FLAG_NO_UI);
    sei.lpVerb = L"open";
    sei.lpFile = uri;
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei) != 0) return true;
    const DWORD err = GetLastError();
    outError = err != 0 ? err : ERROR_GEN_FAILURE;
    return false;
}

bool tryLaunchProcess(const std::string& exePath, std::string_view args, DWORD& outError) {
    outError = 0;
    if (exePath.empty() || !fileExists(exePath)) {
        outError = ERROR_FILE_NOT_FOUND;
        return false;
    }
    const std::wstring exeW = utf8ToWide(exePath);
    const std::wstring dirW = utf8ToWide(winPathDirectory(exePath));
    std::wstring cmdLine = L"\"" + exeW + L"\"";
    if (!args.empty()) {
        cmdLine += L' ';
        cmdLine += utf8ToWide(args);
    }
    std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exeW.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE, 0,
                                   nullptr, dirW.empty() ? nullptr : dirW.c_str(), &si, &pi);
    if (ok == 0) {
        const DWORD err = GetLastError();
        outError = err != 0 ? err : ERROR_GEN_FAILURE;
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void CALLBACK winEventCallback(HWINEVENTHOOK /*hook*/, DWORD /*event*/, HWND hwnd, LONG idObject,
                               LONG idChild, DWORD /*threadId*/, DWORD /*eventTime*/) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || hwnd == nullptr) return;
    if (t_watcherOwner != nullptr) t_watcherOwner->onWindowEvent(hwnd);
}

bool isSafeSteamLanguageToken(std::string_view lang) noexcept {
    if (lang.empty() || lang.size() > 64U) return false;
    for (const char ch : lang) {
        const auto uc = static_cast<unsigned char>(ch);
        const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
                        (uc >= '0' && uc <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

} // namespace

WinAppsPort::~WinAppsPort() { stopWatcher(); }

void WinAppsPort::onWindowEvent(HWND /*hwnd*/) noexcept {
    eventsPending_.store(true, std::memory_order_release);
}

WinAppsEvaluation WinAppsPort::lastEvaluation() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return lastEval_;
}

std::vector<FoundApp> WinAppsPort::list() {
    const WinAppsSnapshot snapshot = collectSnapshot();
    std::lock_guard<std::mutex> lock(mtx_);
    const bool seed = !seeded_;
    seeded_ = true;
    lastEval_ = evaluateWinAppsSnapshot(snapshot, steamHysteresis_, steadyNowMs(), seed);
    return lastEval_.listed;
}

void WinAppsPort::setChangeCallback(std::function<void()> changed) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        onChanged_ = std::move(changed);
    }
    if (onChanged_) {
        startWatcher();
    } else {
        stopWatcher();
    }
}

void WinAppsPort::startWatcher() {
    if (watcherThread_.joinable()) return;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr) return;
    watcherThread_ = std::thread([this] { watcherLoop(); });
}

void WinAppsPort::stopWatcher() {
    if (stopEvent_ != nullptr) SetEvent(stopEvent_);
    const DWORD tid = watcherThreadId_.load(std::memory_order_acquire);
    if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (watcherThread_.joinable()) watcherThread_.join();
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
}

std::vector<std::string> WinAppsPort::loadSteamLocalizedTitles(const std::string& steamDir,
                                                               const std::string& language) {
    std::vector<std::string> titles;
    const std::string lang = isSafeSteamLanguageToken(language) ? language : "english";
    const std::string filePath = normalizeBackslashes(steamDir) + "\\" +
                                 std::string(STEAM_LOCALIZATION_REL_DIR) + "\\" +
                                 std::string(STEAM_LOCALIZATION_FILE_PREFIX) + lang +
                                 std::string(STEAM_LOCALIZATION_FILE_SUFFIX);
    const std::wstring wPath = utf8ToWide(filePath);

    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (GetFileAttributesExW(wPath.c_str(), GetFileExInfoStandard, &attr) == 0) return titles;
    const uint64_t writeTime = (static_cast<uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32U) |
                               static_cast<uint64_t>(attr.ftLastWriteTime.dwLowDateTime);
    const uint64_t fileSize = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32U) |
                              static_cast<uint64_t>(attr.nFileSizeLow);
    if (fileSize == 0 || fileSize > MAX_LOCALIZATION_BYTES) return titles;

    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (locCache_.filePath == wPath && locCache_.writeTime == writeTime) {
            if (!locCache_.title.empty()) titles.push_back(locCache_.title);
            return titles;
        }
    }

    HANDLE file = CreateFileW(wPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return titles;

    std::string content(static_cast<size_t>(fileSize), '\0');
    DWORD bytesRead = 0;
    const BOOL ok =
        ReadFile(file, content.data(), static_cast<DWORD>(content.size()), &bytesRead, nullptr);
    CloseHandle(file);
    if (ok == 0 || bytesRead == 0) return titles;
    content.resize(bytesRead);

    const std::optional<std::string> parsed = parseSteamBigPictureTitle(content);
    {
        std::lock_guard<std::mutex> lock(mtx_);
        locCache_.filePath = wPath;
        locCache_.writeTime = writeTime;
        locCache_.title = parsed.value_or(std::string());
    }
    if (parsed && !parsed->empty()) titles.push_back(*parsed);
    return titles;
}

WinAppsSnapshot WinAppsPort::collectSnapshot() {
    WinAppsSnapshot snapshot;
    EnumDisplayMonitors(nullptr, nullptr, enumMonitorProc,
                        reinterpret_cast<LPARAM>(&snapshot.monitors));
    snapshot.processes = collectInterestingProcesses();

    // Detect Steam via HKCU\Software\Valve\Steam\SteamPath.
    const std::wstring steamKeyW = utf8ToWide(STEAM_REG_SUBKEY);
    const std::string steamRaw =
        readRegistryString(HKEY_CURRENT_USER, steamKeyW.c_str(), L"SteamPath");
    const std::string steamDir = normalizeBackslashes(steamRaw);
    if (!steamDir.empty() && directoryExists(steamDir)) {
        WinInstalledProduct steam;
        steam.id = std::string(STEAM_APP_ID);
        steam.installDir = steamDir;
        steam.source = WinInstallSource::SteamRegistry;
        const std::string lang =
            readRegistryString(HKEY_CURRENT_USER, steamKeyW.c_str(), L"Language");
        steam.localizedTitles = loadSteamLocalizedTitles(steamDir, lang);
        snapshot.installedProducts.push_back(std::move(steam));
    }

    // Detect Playnite: running process -> URI handler -> Uninstall registry -> %LOCALAPPDATA%.
    WinInstalledProduct playnite;
    playnite.id = std::string(PLAYNITE_APP_ID);
    for (const WinProcessInfo& proc : snapshot.processes) {
        const std::string_view name = winPathFileName(proc.imagePath);
        if (!asciiEqualCi(name, PLAYNITE_FULLSCREEN_EXE) &&
            !asciiEqualCi(name, PLAYNITE_DESKTOP_EXE)) {
            continue;
        }
        const std::string dir = winPathDirectory(proc.imagePath);
        const std::string exe = playniteExeInDir(dir);
        if (!exe.empty()) {
            playnite.installDir = dir;
            playnite.executable = exe;
            playnite.source = WinInstallSource::RunningProcess;
            break;
        }
    }
    if (playnite.source == WinInstallSource::None) {
        const std::wstring uriKeyW = utf8ToWide(PLAYNITE_URI_REG_SUBKEY);
        std::string cmd = readRegistryString(HKEY_CURRENT_USER, uriKeyW.c_str(), nullptr);
        if (cmd.empty()) {
            cmd = readRegistryString(HKEY_CLASSES_ROOT, L"Playnite\\shell\\open\\command", nullptr);
        }
        const std::string dir = winPathDirectory(extractWinExePathFromCommandLine(cmd));
        const std::string exe = playniteExeInDir(dir);
        if (!exe.empty()) {
            playnite.installDir = dir;
            playnite.executable = exe;
            playnite.source = WinInstallSource::UriHandler;
        }
    }
    if (playnite.source == WinInstallSource::None) {
        const std::wstring uninstallW = utf8ToWide(PLAYNITE_UNINSTALL_REG_SUBKEY);
        const std::wstring wow64W = utf8ToWide(PLAYNITE_UNINSTALL_WOW64_REG_SUBKEY);
        std::string dir = findPlayniteInUninstallKey(HKEY_CURRENT_USER, uninstallW.c_str());
        if (dir.empty()) dir = findPlayniteInUninstallKey(HKEY_LOCAL_MACHINE, uninstallW.c_str());
        if (dir.empty()) dir = findPlayniteInUninstallKey(HKEY_LOCAL_MACHINE, wow64W.c_str());
        const std::string exe = playniteExeInDir(dir);
        if (!exe.empty()) {
            playnite.installDir = dir;
            playnite.executable = exe;
            playnite.source = WinInstallSource::UninstallRegistry;
        }
    }
    if (playnite.source == WinInstallSource::None) {
        const std::string localAppData = queryLocalAppData();
        if (!localAppData.empty()) {
            const std::string dir =
                localAppData + "\\" + std::string(PLAYNITE_DEFAULT_LOCAL_SUBDIR);
            const std::string exe = playniteExeInDir(dir);
            if (!exe.empty()) {
                playnite.installDir = dir;
                playnite.executable = exe;
                playnite.source = WinInstallSource::DefaultLocalAppData;
            }
        }
    }
    if (playnite.source != WinInstallSource::None) {
        snapshot.installedProducts.push_back(std::move(playnite));
    }

    // Collect only top-level SDL_app windows owned by steamwebhelper.exe PIDs.
    std::set<uint32_t> steamPids;
    for (const WinProcessInfo& proc : snapshot.processes) {
        if (asciiEqualCi(winPathFileName(proc.imagePath), STEAM_HELPER_EXE)) {
            steamPids.insert(proc.pid);
        }
    }
    if (!steamPids.empty()) {
        WindowCollectCtx ctx{&steamPids, &snapshot.topLevelWindows};
        EnumWindows(enumWindowProc, reinterpret_cast<LPARAM>(&ctx));
    }

    return snapshot;
}

std::string WinAppsPort::resolvePlayniteExe() {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        for (const WinAppEvaluation& app : lastEval_.details) {
            if (app.id == PLAYNITE_APP_ID && app.offered && fileExists(app.detectedPath)) {
                return app.detectedPath;
            }
        }
    }
    const WinAppsSnapshot snap = collectSnapshot();
    for (const WinInstalledProduct& prod : snap.installedProducts) {
        if (prod.id == PLAYNITE_APP_ID && !prod.executable.empty()) return prod.executable;
    }
    return {};
}

std::optional<int64_t> WinAppsPort::start(const std::string& id) {
    if (id == DESKTOP_APP_ID) return std::nullopt;
    DWORD err = 0;
    if (id == STEAM_APP_ID) {
        if (tryOpenShellUri(utf8ToWide(STEAM_OPEN_URI).c_str(), err)) return std::nullopt;
        return static_cast<int64_t>(err);
    }
    if (id == PLAYNITE_APP_ID) {
        if (tryLaunchProcess(resolvePlayniteExe(), PLAYNITE_LAUNCH_ARGS, err)) return std::nullopt;
        return static_cast<int64_t>(err);
    }
    return static_cast<int64_t>(ERROR_FILE_NOT_FOUND);
}

void WinAppsPort::bringForward(const std::string& id) {
    if (id == DESKTOP_APP_ID) return;
    DWORD err = 0;
    if (id == STEAM_APP_ID) {
        uint64_t hwndVal = 0;
        uint32_t expectedPid = 0;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            for (const WinAppEvaluation& app : lastEval_.details) {
                if (app.id == STEAM_APP_ID) {
                    hwndVal = app.matchedHwnd;
                    expectedPid = app.matchedPid;
                }
            }
        }
        if (hwndVal != 0) {
            auto* hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwndVal));
            if (IsWindow(hwnd) != 0) {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                wchar_t classBuf[128] = {};
                const int classLen =
                    GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
                const bool classMatches =
                    classLen > 0 &&
                    asciiEqualCi(wideToUtf8(classBuf, static_cast<size_t>(classLen)),
                                 STEAM_BP_WINDOW_CLASS);
                const bool pidMatches =
                    expectedPid == 0U || static_cast<uint32_t>(pid) == expectedPid;
                if (classMatches && pidMatches) {
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
            }
        }
        if (!tryOpenShellUri(utf8ToWide(STEAM_OPEN_URI).c_str(), err)) return;
        return;
    }
    if (id == PLAYNITE_APP_ID) {
        if (!tryLaunchProcess(resolvePlayniteExe(), PLAYNITE_LAUNCH_ARGS, err)) return;
    }
}

void WinAppsPort::askToClose(const std::string& id) {
    if (id == DESKTOP_APP_ID) return;
    DWORD err = 0;
    if (id == STEAM_APP_ID) {
        if (!tryOpenShellUri(utf8ToWide(STEAM_CLOSE_URI).c_str(), err)) return;
        return;
    }
    if (id == PLAYNITE_APP_ID) {
        if (!tryLaunchProcess(resolvePlayniteExe(), PLAYNITE_SHUTDOWN_ARGS, err)) return;
    }
}

WinAppsEvaluation WinAppsPort::refreshLocked(bool seedInitial) {
    const WinAppsSnapshot snap = collectSnapshot();
    std::lock_guard<std::mutex> lock(mtx_);
    const bool seed = seedInitial && !seeded_;
    seeded_ = true;
    lastEval_ = evaluateWinAppsSnapshot(snap, steamHysteresis_, steadyNowMs(), seed);
    return lastEval_;
}

void WinAppsPort::watcherLoop() {
    const ScopedThreadRole role(ThreadRole::Background);
    watcherThreadId_.store(GetCurrentThreadId(), std::memory_order_release);
    t_watcherOwner = this;

    // Ensure this thread has a message queue before installing WinEvent hooks.
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    const DWORD hookFlags =
        static_cast<DWORD>(WINEVENT_OUTOFCONTEXT) | static_cast<DWORD>(WINEVENT_SKIPOWNPROCESS);
    HWINEVENTHOOK lifecycleHook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, nullptr,
                                                  winEventCallback, 0, 0, hookFlags);
    HWINEVENTHOOK nameHook = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE,
                                             nullptr, winEventCallback, 0, 0, hookFlags);
    HWINEVENTHOOK fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                           nullptr, winEventCallback, 0, 0, hookFlags);

    struct TrackedProcess {
        uint32_t pid = 0;
        HANDLE handle = nullptr;
    };
    std::vector<TrackedProcess> tracked;

    const auto syncTrackedProcesses = [&](const WinAppsEvaluation& eval) {
        std::set<uint32_t> desired;
        for (const WinAppEvaluation& app : eval.details) {
            if (app.matchedPid != 0 && desired.size() < MAX_TRACKED_PROCESSES) {
                desired.insert(app.matchedPid);
            }
        }
        auto it = tracked.begin();
        while (it != tracked.end()) {
            if (desired.find(it->pid) == desired.end()) {
                if (it->handle != nullptr) CloseHandle(it->handle);
                it = tracked.erase(it);
            } else {
                ++it;
            }
        }
        for (const uint32_t pid : desired) {
            const auto found =
                std::find_if(tracked.begin(), tracked.end(),
                             [pid](const TrackedProcess& tp) { return tp.pid == pid; });
            if (found != tracked.end()) continue;
            HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
            if (h != nullptr) tracked.push_back(TrackedProcess{pid, h});
        }
    };

    std::vector<FoundApp> previousListed = refreshLocked(true).listed;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        syncTrackedProcesses(lastEval_);
    }

    int64_t burstStartedAtMs = 0;

    while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
        // Drain pending Win32 hook messages without blocking.
        MSG msg{};
        bool quitRequested = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != 0) {
            if (msg.message == WM_QUIT) {
                quitRequested = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quitRequested) break;

        const bool hasEvents = eventsPending_.load(std::memory_order_acquire);
        const int64_t nowMs = steadyNowMs();
        if (hasEvents && burstStartedAtMs == 0) burstStartedAtMs = nowMs;
        const bool burstExpired = hasEvents && (nowMs - burstStartedAtMs >= WIN_EVENT_MAX_DEFER_MS);

        if (!burstExpired) {
            DWORD waitMs = WIN_APPS_WATCHDOG_POLL_MS;
            if (hasEvents) {
                waitMs = WIN_EVENT_COALESCE_MS;
            } else {
                std::optional<int64_t> nextTransition;
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    nextTransition = hysteresisNextTransitionMs(
                        steamHysteresis_, STEAM_ENTER_HYSTERESIS_MS, STEAM_LEAVE_HYSTERESIS_MS);
                }
                if (nextTransition) {
                    const int64_t remaining = *nextTransition - nowMs;
                    waitMs = remaining <= 1 ? 1U
                                            : static_cast<DWORD>(std::min<int64_t>(
                                                  remaining, WIN_APPS_WATCHDOG_POLL_MS));
                }
            }

            HANDLE handles[1 + MAX_TRACKED_PROCESSES] = {};
            DWORD handleCount = 0;
            handles[handleCount++] = stopEvent_;
            for (const TrackedProcess& tp : tracked) {
                if (handleCount < static_cast<DWORD>(std::size(handles))) {
                    handles[handleCount++] = tp.handle;
                }
            }

            const DWORD waitRes =
                MsgWaitForMultipleObjects(handleCount, handles, FALSE, waitMs, QS_ALLINPUT);
            if (waitRes == WAIT_OBJECT_0) break;

            // Hook messages arrived: loop back to drain and coalesce before re-scanning.
            if (waitRes == WAIT_OBJECT_0 + handleCount) continue;

            // Immediately close and drop any signaled exited process handle so a
            // zombie process still visible in a snapshot can never busy-spin the loop.
            if (waitRes >= WAIT_OBJECT_0 + 1U && waitRes < WAIT_OBJECT_0 + handleCount) {
                const auto idx = static_cast<size_t>(waitRes - (WAIT_OBJECT_0 + 1U));
                if (idx < tracked.size()) {
                    if (tracked[idx].handle != nullptr) CloseHandle(tracked[idx].handle);
                    tracked.erase(tracked.begin() + static_cast<std::ptrdiff_t>(idx));
                }
            }
            for (auto it = tracked.begin(); it != tracked.end();) {
                if (it->handle != nullptr && WaitForSingleObject(it->handle, 0) == WAIT_OBJECT_0) {
                    CloseHandle(it->handle);
                    it = tracked.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Either a tracked process exited, a hysteresis deadline arrived, a coalesced
        // window-event burst settled, or the slow watchdog backstop ticked.
        eventsPending_.store(false, std::memory_order_release);
        burstStartedAtMs = 0;
        const WinAppsEvaluation updated = refreshLocked(false);
        syncTrackedProcesses(updated);

        if (updated.listed != previousListed) {
            previousListed = updated.listed;
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(mtx_);
                cb = onChanged_;
            }
            if (cb) cb();
        }
    }

    for (const TrackedProcess& tp : tracked) {
        if (tp.handle != nullptr) CloseHandle(tp.handle);
    }
    if (fgHook != nullptr) UnhookWinEvent(fgHook);
    if (nameHook != nullptr) UnhookWinEvent(nameHook);
    if (lifecycleHook != nullptr) UnhookWinEvent(lifecycleHook);
    t_watcherOwner = nullptr;
    watcherThreadId_.store(0, std::memory_order_release);
}

} // namespace satellite::screen
