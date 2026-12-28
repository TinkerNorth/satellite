// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_apps_port.h"

#include "core/screen/steam_vdf.h"

#include <filesystem>
#include <fstream>

#include "core/tracked_mutex.h"

#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <cctype>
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
constexpr DWORD DWM_ATTR_CLOAKED = 14U;
constexpr int64_t GRACEFUL_URI_WAIT_MS = 1500;
constexpr int64_t FORCE_WM_CLOSE_GRACE_MS = 500;
constexpr int64_t CLOSE_POLL_STEP_MS = 100;
constexpr DWORD TERMINATE_WAIT_MS = 1000;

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

std::string queryKnownFolder(REFKNOWNFOLDERID folderId) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(folderId, 0, nullptr, &raw)) || raw == nullptr) { return {}; }
    std::string out = wideToUtf8(raw, wcslen(raw));
    CoTaskMemFree(raw);
    return out;
}

std::string queryLocalAppData() { return queryKnownFolder(FOLDERID_LocalAppData); }
std::string queryRoamingAppData() { return queryKnownFolder(FOLDERID_RoamingAppData); }
std::string queryProgramData() { return queryKnownFolder(FOLDERID_ProgramData); }

std::string toLowerWinPath(std::string path) {
    path = normalizeBackslashes(std::move(path));
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!path.empty() && path.back() != '\\') path.push_back('\\');
    return path;
}

// Copy-on-read Win32 file reader sharing READ|WRITE|DELETE so Playnite's active
// LiteDB file handle never blocks Satellite from taking a clean read-only snapshot.
std::vector<uint8_t> readWinFileCopyOnRead(const std::filesystem::path& p, size_t maxBytes) {
    const std::wstring wPath = p.wstring();
    HANDLE file = CreateFileW(wPath.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};

    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) == 0 || size.QuadPart <= 0 ||
        static_cast<uint64_t>(size.QuadPart) > maxBytes) {
        CloseHandle(file);
        return {};
    }

    std::vector<uint8_t> buf(static_cast<size_t>(size.QuadPart));
    size_t totalRead = 0;
    while (totalRead < buf.size()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<size_t>(buf.size() - totalRead, size_t{4} * 1024U * 1024U));
        DWORD got = 0;
        if (ReadFile(file, buf.data() + totalRead, chunk, &got, nullptr) == 0 || got == 0U) break;
        totalRead += got;
    }
    CloseHandle(file);
    buf.resize(totalRead);
    return buf;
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
    HRESULT(WINAPI* dwmGetAttr)(HWND, DWORD, PVOID, DWORD) = nullptr;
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

    DWORD cloakedVal = 0;
    bool cloaked = false;
    if (ctx->dwmGetAttr != nullptr &&
        SUCCEEDED(ctx->dwmGetAttr(hwnd, DWM_ATTR_CLOAKED, &cloakedVal, sizeof(cloakedVal)))) {
        cloaked = cloakedVal != 0U;
    }

    WinWindowInfo win;
    win.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    win.ownerPid = static_cast<uint32_t>(pid);
    win.className = className;
    if (titleLen > 0) win.title = wideToUtf8(titleBuf, static_cast<size_t>(titleLen));
    win.visible = IsWindowVisible(hwnd) != 0;
    win.rect = {rc.left, rc.top, rc.right, rc.bottom};
    win.cloaked = cloaked;
    ctx->out->push_back(std::move(win));
    return TRUE;
}

uint64_t packFileTime(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32U) |
           static_cast<uint64_t>(ft.dwLowDateTime);
}

std::optional<WinProcessIdentity> queryIdentityFromHandle(HANDLE proc, uint32_t pid) {
    DWORD exitCode = 0;
    if (GetExitCodeProcess(proc, &exitCode) == 0 || exitCode != STILL_ACTIVE) return std::nullopt;
    FILETIME createTime{};
    FILETIME exitTime{};
    FILETIME kernelTime{};
    FILETIME userTime{};
    if (GetProcessTimes(proc, &createTime, &exitTime, &kernelTime, &userTime) == 0) {
        return std::nullopt;
    }
    wchar_t pathBuf[1024] = {};
    auto pathLen = static_cast<DWORD>(std::size(pathBuf));
    if (QueryFullProcessImageNameW(proc, 0, pathBuf, &pathLen) == 0 || pathLen == 0U) {
        return std::nullopt;
    }
    WinProcessIdentity id;
    id.pid = pid;
    id.createTime100ns = packFileTime(createTime);
    id.imagePath = wideToUtf8(pathBuf, pathLen);
    return id;
}

std::optional<WinProcessIdentity> queryProcessIdentity(uint32_t pid) {
    if (pid <= 1U) return std::nullopt;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (proc == nullptr) return std::nullopt;
    std::optional<WinProcessIdentity> id = queryIdentityFromHandle(proc, pid);
    CloseHandle(proc);
    return id;
}

std::vector<WinProcessIdentity> collectVerifiedProcesses(std::string_view expectedExe,
                                                         std::string_view expectedDir) {
    std::vector<WinProcessIdentity> out;
    const auto selfPid = static_cast<uint32_t>(GetCurrentProcessId());
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snap, &entry) != 0) {
        do {
            if (entry.cntThreads == 0U) continue;
            const std::string exeName = wideToUtf8(entry.szExeFile, wcslen(entry.szExeFile));
            if (!asciiEqualCi(exeName, expectedExe)) continue;
            const std::optional<WinProcessIdentity> id =
                queryProcessIdentity(static_cast<uint32_t>(entry.th32ProcessID));
            if (id && isWinProcessTargetSafe(*id, selfPid, expectedExe, expectedDir)) {
                out.push_back(*id);
            }
        } while (Process32NextW(snap, &entry) != 0);
    }
    CloseHandle(snap);
    return out;
}

struct PostCloseCtx {
    const std::vector<WinProcessIdentity>* targets = nullptr;
    std::string_view requiredClass;
    uint32_t selfPid = 0;
    size_t posted = 0;
};

BOOL CALLBACK postCloseWindowProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<PostCloseCtx*>(lParam);
    if (IsWindowVisible(hwnd) == 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    const auto matched = std::find_if(ctx->targets->begin(), ctx->targets->end(),
                                      [pid](const WinProcessIdentity& t) { return t.pid == pid; });
    if (matched == ctx->targets->end()) return TRUE;

    if (!ctx->requiredClass.empty()) {
        wchar_t classBuf[128] = {};
        const int classLen = GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
        if (classLen <= 0 || !asciiEqualCi(wideToUtf8(classBuf, static_cast<size_t>(classLen)),
                                           ctx->requiredClass)) {
            return TRUE;
        }
    }

    const std::optional<WinProcessIdentity> live = queryProcessIdentity(static_cast<uint32_t>(pid));
    if (!live || !winProcessIdentityMatches(*matched, *live) ||
        !isProcessKillSafe(live->pid, ctx->selfPid, live->imagePath)) {
        return TRUE;
    }
    if (PostMessageW(hwnd, WM_CLOSE, 0, 0) != 0) ++ctx->posted;
    return TRUE;
}

size_t postCloseToVerifiedWindows(const std::vector<WinProcessIdentity>& targets,
                                  std::string_view requiredClass) {
    if (targets.empty()) return 0;
    PostCloseCtx ctx;
    ctx.targets = &targets;
    ctx.requiredClass = requiredClass;
    ctx.selfPid = static_cast<uint32_t>(GetCurrentProcessId());
    EnumWindows(postCloseWindowProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.posted;
}

bool terminateVerifiedProcess(const WinProcessIdentity& target, std::string_view expectedExe,
                              std::string_view expectedDir) {
    const auto selfPid = static_cast<uint32_t>(GetCurrentProcessId());
    if (!isWinProcessTargetSafe(target, selfPid, expectedExe, expectedDir)) return false;

    HANDLE proc = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                              FALSE, static_cast<DWORD>(target.pid));
    if (proc == nullptr) return false;

    // Re-verify process creation time and full image path on the opened handle itself
    // to close the PID-reuse TOCTOU race before calling TerminateProcess.
    const std::optional<WinProcessIdentity> live = queryIdentityFromHandle(proc, target.pid);
    bool terminated = false;
    if (live && winProcessIdentityMatches(target, *live) &&
        isWinProcessTargetSafe(*live, selfPid, expectedExe, expectedDir)) {
        if (TerminateProcess(proc, 1U) != 0) {
            terminated = true;
            WaitForSingleObject(proc, TERMINATE_WAIT_MS);
        }
    }
    CloseHandle(proc);
    return terminated;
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

BOOL CALLBACK closePidWindowProc(HWND hwnd, LPARAM lp) {
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid == static_cast<DWORD>(lp) && IsWindowVisible(hwnd) != 0) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

} // namespace

WinAppsPort::WinAppsPort() : dwmMod_(win::loadSystem32Dll(L"dwmapi.dll")) {
    dwmGetWindowAttr_ =
        win::procAddress<DwmGetWindowAttributeFn>(dwmMod_.get(), "DwmGetWindowAttribute");
    LibraryIndexService::Config idxCfg;
    idxCfg.scanDebounce = DEFAULT_LIBRARY_SCAN_DEBOUNCE;
    idxCfg.maxCacheBytes = MAX_ART_CACHE_BYTES;
    idxCfg.onSnapshotUpdated = [this](uint64_t) {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            cb = onChanged_;
        }
        if (cb) cb();
    };
    libraryIndex_ = std::make_unique<LibraryIndexService>(
        [this]() { return scanLocalGamesCatalog(); }, std::move(idxCfg));
    libraryIndex_->start();
    libraryIndex_->requestRefresh(/*immediate=*/true);
}

WinAppsPort::~WinAppsPort() {
    stopWatcher();
    if (libraryIndex_) libraryIndex_->stop();
}

void WinAppsPort::onWindowEvent(HWND /*hwnd*/) noexcept {
    eventsPending_.store(true, std::memory_order_release);
}

WinAppsEvaluation WinAppsPort::lastEvaluation() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return lastEval_;
}

void WinAppsPort::setDiscoverLocalGames(bool enabled) {
    const bool prev = discoverLocalGames_.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled && libraryIndex_) libraryIndex_->requestRefresh(/*immediate=*/true);
}

namespace {

uint64_t readSteamRunningAppIdReg() noexcept {
    DWORD val = 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"RunningAppID",
                     RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return static_cast<uint64_t>(val);
    }
    return 0ULL;
}

struct RunningWinProc {
    DWORD pid = 0;
    std::string fullPath;
    std::string lowerPath;
};

std::vector<RunningWinProc> collectRunningWinGameProcs() {
    std::vector<RunningWinProc> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    const DWORD selfPid = GetCurrentProcessId();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe) != 0) {
        do {
            if (pe.th32ProcessID <= 4 || pe.th32ProcessID == selfPid) continue;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (h == nullptr) continue;
            wchar_t pathBuf[1024] = {};
            auto len = static_cast<DWORD>(std::size(pathBuf));
            if (QueryFullProcessImageNameW(h, 0, pathBuf, &len) != 0 && len > 0) {
                std::string full = wideToUtf8(pathBuf, len);
                if (isGameProcessKillSafe(static_cast<int64_t>(pe.th32ProcessID),
                                          static_cast<int64_t>(selfPid), full)) {
                    std::string lower = normalizeBackslashes(full);
                    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
                        return static_cast<char>(std::tolower(c));
                    });
                    out.push_back({pe.th32ProcessID, std::move(full), std::move(lower)});
                }
            }
            CloseHandle(h);
        } while (Process32NextW(snap, &pe) != 0);
    }
    CloseHandle(snap);
    return out;
}

std::vector<DWORD> findWinGamePidsUnderDir(const std::string& commonDirLower) {
    std::vector<DWORD> out;
    if (commonDirLower.empty()) return out;
    for (const RunningWinProc& p : collectRunningWinGameProcs()) {
        if (p.lowerPath.starts_with(commonDirLower)) out.push_back(p.pid);
    }
    return out;
}

std::filesystem::path resolveWinPlayniteDbDir(const std::string& playniteExeDir,
                                              const std::string& roamingAppData) {
    auto tryConfigFile = [](const std::filesystem::path& cfgPath,
                            const std::filesystem::path& baseDir) -> std::filesystem::path {
        const std::string text = readBoundedFile(cfgPath, size_t{512} * 1024U);
        if (text.empty()) return {};
        const auto dbPathStr = parsePlayniteConfigDatabasePath(text);
        if (!dbPathStr || dbPathStr->empty()) return {};
        std::filesystem::path p(*dbPathStr);
        if (p.is_relative() && !baseDir.empty()) p = baseDir / p;
        std::error_code ec;
        return std::filesystem::is_directory(p, ec) ? p : std::filesystem::path();
    };

    if (!playniteExeDir.empty()) {
        const std::filesystem::path exeDir(playniteExeDir);
        if (auto p = tryConfigFile(exeDir / "config.json", exeDir); !p.empty()) return p;
    }
    if (!roamingAppData.empty()) {
        const std::filesystem::path roamDir = std::filesystem::path(roamingAppData) / "Playnite";
        if (auto p = tryConfigFile(roamDir / "config.json", roamDir); !p.empty()) return p;
        const std::filesystem::path defLib = roamDir / "library";
        std::error_code ec;
        if (std::filesystem::is_directory(defLib, ec)) return defLib;
    }
    return {};
}

void scanWinGogRegistryGames(LauncherScanContext& ctx, const std::string& programData) {
    const std::filesystem::path webcache =
        programData.empty()
            ? std::filesystem::path()
            : (std::filesystem::path(programData) / "GOG.com" / "Galaxy" / "webcache");
    constexpr std::array<const wchar_t*, 2> GOG_KEYS = {
        L"SOFTWARE\\WOW6432Node\\GOG.com\\Games",
        L"SOFTWARE\\GOG.com\\Games",
    };
    for (const wchar_t* subkey : GOG_KEYS) {
        HKEY parent = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE,
                          &parent) != ERROR_SUCCESS) {
            continue;
        }
        wchar_t childName[256] = {};
        for (DWORD index = 0;; ++index) {
            auto nameLen = static_cast<DWORD>(std::size(childName));
            const LONG rc = RegEnumKeyExW(parent, index, childName, &nameLen, nullptr, nullptr,
                                          nullptr, nullptr);
            if (rc == ERROR_NO_MORE_ITEMS) break;
            if (rc != ERROR_SUCCESS) continue;
            const std::wstring fullSub = std::wstring(subkey) + L"\\" + childName;
            const std::string gamePath =
                readRegistryString(HKEY_LOCAL_MACHINE, fullSub.c_str(), L"path");
            if (!gamePath.empty() && directoryExists(gamePath)) {
                scanGogInstallDirectory(gamePath, webcache, ctx);
            }
        }
        RegCloseKey(parent);
    }
}

void scanWinXboxGdkPackages(LauncherScanContext& ctx) {
    constexpr const wchar_t* PKG_KEY =
        L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\"
        L"AppModel\\Repository\\Packages";
    HKEY parent = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, PKG_KEY, 0, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE,
                      &parent) != ERROR_SUCCESS) {
        return;
    }
    wchar_t pkgName[256] = {};
    for (DWORD index = 0;; ++index) {
        auto nameLen = static_cast<DWORD>(std::size(pkgName));
        const LONG rc =
            RegEnumKeyExW(parent, index, pkgName, &nameLen, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS) continue;
        const std::wstring fullSub = std::wstring(PKG_KEY) + L"\\" + pkgName;
        const std::string root =
            readRegistryString(HKEY_CURRENT_USER, fullSub.c_str(), L"PackageRootFolder");
        if (root.empty() || !fileExists(root + "\\MicrosoftGame.config")) continue;

        std::string familyName =
            readRegistryString(HKEY_CURRENT_USER, fullSub.c_str(), L"PackageFamilyName");
        if (familyName.empty()) {
            // Derive PackageFamilyName from PackageFullName
            // `<Name>_<Version>_<Arch>_<Res>_<PubId>`.
            const std::string fullName = wideToUtf8(pkgName, wcslen(pkgName));
            const size_t firstUs = fullName.find('_');
            const size_t lastUs = fullName.rfind('_');
            if (firstUs != std::string::npos && lastUs != std::string::npos && lastUs > firstUs) {
                familyName = fullName.substr(0, firstUs) + fullName.substr(lastUs);
            } else {
                familyName = fullName;
            }
        }
        scanXboxPackageRoot(root, familyName, ctx);
    }
    RegCloseKey(parent);
}

} // namespace

LibraryScanResult WinAppsPort::scanLocalGamesCatalog() {
    LibraryScanResult result;
    if (!discoverLocalGames_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(metaMtx_);
        installDirsLower_.clear();
        launchUris_.clear();
        launchExes_.clear();
        launchArgs_.clear();
        xboxAumids_.clear();
        return result;
    }

    LauncherScanContext ctx;

    // 1. Steam (store manifests + localconfig.vdf + shortcuts.vdf + custom grids + hashed cache).
    const std::string steamDir = resolveSteamDir();
    if (!steamDir.empty()) scanSteamRootDirectory(steamDir, ctx);

    const std::string roamingAppData = queryRoamingAppData();
    const std::string programData = queryProgramData();

    // 2. Playnite 9/10 LiteDB v5 (copy-on-read snapshot) + Playnite 8 JSON fallback.
    const std::string playniteDir = winPathDirectory(resolvePlayniteExe());
    const std::filesystem::path playniteDb = resolveWinPlayniteDbDir(playniteDir, roamingAppData);
    if (!playniteDb.empty()) {
        const auto gamesBytes =
            readWinFileCopyOnRead(playniteDb / "games.db", size_t{64} * 1024U * 1024U);
        if (!gamesBytes.empty()) {
            const auto sourcesBytes =
                readWinFileCopyOnRead(playniteDb / "sources.db", size_t{4} * 1024U * 1024U);
            const auto genresBytes =
                readWinFileCopyOnRead(playniteDb / "genres.db", size_t{4} * 1024U * 1024U);
            buildPlayniteScannedEntries(playniteDb, gamesBytes, sourcesBytes, genresBytes, ctx);
        } else {
            scanPlayniteDatabaseDirectory(playniteDb, ctx);
        }
    }

    // 3. Heroic Games Launcher (`%APPDATA%\heroic`).
    if (!roamingAppData.empty()) {
        scanHeroicConfigDirectory(std::filesystem::path(roamingAppData) / "heroic", ctx);
    }

    // 4. Native Epic Games Launcher (`%PROGRAMDATA%\Epic\EpicGamesLauncher\Data\Manifests`).
    if (!programData.empty()) {
        scanEpicManifestsDirectory(std::filesystem::path(programData) / "Epic" /
                                       "EpicGamesLauncher" / "Data" / "Manifests",
                                   ctx);
    }

    // 5. Native GOG Galaxy registry + `goggame-*.info` + offline webcache.
    scanWinGogRegistryGames(ctx, programData);

    // 6. Xbox / PC Game Pass GDK packages (`MicrosoftGame.config` + offline PNGs).
    scanWinXboxGdkPackages(ctx);

    {
        std::lock_guard<std::mutex> lock(metaMtx_);
        installDirsLower_.clear();
        for (const auto& [id, dir] : ctx.installDirs) installDirsLower_[id] = toLowerWinPath(dir);
        launchUris_ = std::move(ctx.launchUris);
        launchExes_ = std::move(ctx.launchExes);
        launchArgs_ = std::move(ctx.launchArgs);
        xboxAumids_ = std::move(ctx.xboxAumids);
    }

    result.entries = std::move(ctx.entries);
    return result;
}

std::vector<FoundApp> WinAppsPort::buildMergedCatalog(bool capToMaxApps) {
    const WinAppsSnapshot snapshot = collectSnapshot();
    const int64_t nowMs = steadyNowMs();
    const bool closingSteam = closingSteam_.load(std::memory_order_acquire) &&
                              nowMs < fastPollUntilMs_.load(std::memory_order_acquire);
    std::vector<FoundApp> launchers;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        const bool seed = !seeded_;
        seeded_ = true;
        lastEval_ = evaluateWinAppsSnapshot(snapshot, steamHysteresis_, nowMs, seed, closingSteam);
        for (const WinAppEvaluation& app : lastEval_.details) {
            if (app.id == STEAM_APP_ID && !app.running) {
                closingSteam_.store(false, std::memory_order_release);
            }
        }
        launchers = lastEval_.listed;
    }

    if (!discoverLocalGames_.load(std::memory_order_acquire) || !libraryIndex_) {
        sortLibraryApps(launchers);
        return launchers;
    }

    // Share one cached LibraryIndexService snapshot between list() and library() without
    // blocking ScreenWorker inside onPort(); background scan notifies onChanged_ when ready.
    const auto libSnap = libraryIndex_->snapshot();
    if (!libSnap || libSnap->catalogVersion == 0U) {
        libraryIndex_->requestRefresh(/*immediate=*/true);
    }
    std::vector<FoundApp> games = libSnap ? libSnap->apps : std::vector<FoundApp>{};

    if (!games.empty()) {
        const uint64_t runningRegId = readSteamRunningAppIdReg();
        const std::vector<RunningWinProc> procs = collectRunningWinGameProcs();
        std::unordered_map<std::string, std::string> dirs;
        {
            std::lock_guard<std::mutex> lock(metaMtx_);
            dirs = installDirsLower_;
        }
        for (FoundApp& g : games) {
            bool running = (g.steamAppId && runningRegId != 0ULL && *g.steamAppId == runningRegId);
            if (!running) {
                if (const auto it = dirs.find(g.id); it != dirs.end() && !it->second.empty()) {
                    for (const RunningWinProc& proc : procs) {
                        if (proc.lowerPath.starts_with(it->second)) {
                            running = true;
                            break;
                        }
                    }
                }
            }
            g.running = running;
        }
    }

    std::vector<FoundApp> merged = std::move(launchers);
    merged.reserve(merged.size() + games.size());
    for (FoundApp& g : games) merged.push_back(std::move(g));
    sortLibraryApps(merged);

    if (capToMaxApps && merged.size() + 1U > MAX_APPS) merged.resize(MAX_APPS - 1U);
    return merged;
}

std::vector<FoundApp> WinAppsPort::list() { return buildMergedCatalog(/*capToMaxApps=*/true); }

std::vector<FoundApp> WinAppsPort::library() { return buildMergedCatalog(/*capToMaxApps=*/false); }

std::optional<AppArtFile> WinAppsPort::appArt(const std::string& id, std::string_view variant) {
    const ArtLookupResult res = lookupArt(id, variant, {});
    if (res.status == ArtLookupStatus::Found) return res.file;
    return std::nullopt;
}

ArtLookupResult WinAppsPort::lookupArt(const std::string& id, std::string_view variant,
                                       std::string_view ifNoneMatch, bool allowFallback) {
    if (!libraryIndex_) {
        return {ArtLookupStatus::NotFound, std::nullopt, {}, parseAppArtVariant(variant), {}};
    }
    return libraryIndex_->getArt(id, variant, ifNoneMatch, allowFallback);
}

uint64_t WinAppsPort::catalogVersion() const {
    if (!libraryIndex_) return 0;
    const auto snap = libraryIndex_->snapshot();
    return snap ? snap->catalogVersion : 0U;
}

void WinAppsPort::requestLibraryRefresh(bool immediate) {
    if (libraryIndex_) libraryIndex_->requestRefresh(immediate);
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
    wakeEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr || wakeEvent_ == nullptr) {
        if (stopEvent_ != nullptr) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
        if (wakeEvent_ != nullptr) {
            CloseHandle(wakeEvent_);
            wakeEvent_ = nullptr;
        }
        return;
    }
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
    if (wakeEvent_ != nullptr) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void WinAppsPort::armFastPoll(bool steamClosing) {
    fastPollUntilMs_.store(steadyNowMs() + WIN_APPS_FAST_POLL_WINDOW_MS, std::memory_order_release);
    if (steamClosing) closingSteam_.store(true, std::memory_order_release);
    if (wakeEvent_ != nullptr) SetEvent(wakeEvent_);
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
        WindowCollectCtx ctx{&steamPids, &snapshot.topLevelWindows, dwmGetWindowAttr_};
        EnumWindows(enumWindowProc, reinterpret_cast<LPARAM>(&ctx));
    }

    return snapshot;
}

std::string WinAppsPort::resolveSteamDir() {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        for (const WinAppEvaluation& app : lastEval_.details) {
            if (app.id == STEAM_APP_ID && app.offered && directoryExists(app.detectedPath)) {
                return app.detectedPath;
            }
        }
    }
    const std::wstring steamKeyW = utf8ToWide(STEAM_REG_SUBKEY);
    const std::string raw = readRegistryString(HKEY_CURRENT_USER, steamKeyW.c_str(), L"SteamPath");
    const std::string norm = normalizeBackslashes(raw);
    return directoryExists(norm) ? norm : std::string();
}

bool WinAppsPort::isAppRunningNow(const std::string& id) {
    const WinAppsSnapshot snap = collectSnapshot();
    HysteresisState immediate;
    const WinAppsEvaluation eval = evaluateWinAppsSnapshot(snap, immediate, steadyNowMs(), true);
    for (const WinAppEvaluation& app : eval.details) {
        if (app.id == id) return app.rawRunning;
    }
    return false;
}

bool WinAppsPort::waitForAppExit(const std::string& id, int64_t timeoutMs) {
    const int64_t deadline = steadyNowMs() + timeoutMs;
    while (steadyNowMs() < deadline) {
        if (!isAppRunningNow(id)) return true;
        Sleep(static_cast<DWORD>(CLOSE_POLL_STEP_MS));
    }
    return !isAppRunningNow(id);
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
    if (const auto steamId = parseSteamAppIdString(id)) {
        const std::wstring uri = utf8ToWide("steam://rungameid/" + std::to_string(*steamId));
        if (tryOpenShellUri(uri.c_str(), err)) {
            armFastPoll(false);
            return std::nullopt;
        }
        return static_cast<int64_t>(err);
    }
    if (id == STEAM_APP_ID) {
        closingSteam_.store(false, std::memory_order_release);
        if (tryOpenShellUri(utf8ToWide(STEAM_OPEN_URI).c_str(), err)) return std::nullopt;
        return static_cast<int64_t>(err);
    }
    if (id == PLAYNITE_APP_ID) {
        if (tryLaunchProcess(resolvePlayniteExe(), PLAYNITE_LAUNCH_ARGS, err)) return std::nullopt;
        return static_cast<int64_t>(err);
    }

    std::string uri;
    std::string aumid;
    std::string exe;
    std::string args;
    {
        std::lock_guard<std::mutex> lock(metaMtx_);
        if (const auto it = launchUris_.find(id); it != launchUris_.end()) uri = it->second;
        if (const auto it = xboxAumids_.find(id); it != xboxAumids_.end()) aumid = it->second;
        if (const auto it = launchExes_.find(id); it != launchExes_.end()) exe = it->second;
        if (const auto it = launchArgs_.find(id); it != launchArgs_.end()) args = it->second;
    }
    if (!uri.empty()) {
        if (tryOpenShellUri(utf8ToWide(uri).c_str(), err)) {
            armFastPoll(false);
            return std::nullopt;
        }
        return static_cast<int64_t>(err);
    }
    if (!aumid.empty()) {
        const std::wstring shellTarget = utf8ToWide("shell:AppsFolder\\" + aumid);
        if (tryOpenShellUri(shellTarget.c_str(), err)) {
            armFastPoll(false);
            return std::nullopt;
        }
        return static_cast<int64_t>(err);
    }
    if (!exe.empty()) {
        if (tryLaunchProcess(exe, args, err)) {
            armFastPoll(false);
            return std::nullopt;
        }
        return static_cast<int64_t>(err);
    }
    return static_cast<int64_t>(ERROR_FILE_NOT_FOUND);
}

void WinAppsPort::bringForward(const std::string& id) {
    if (id == DESKTOP_APP_ID) return;
    DWORD err = 0;
    if (id == STEAM_APP_ID) {
        closingSteam_.store(false, std::memory_order_release);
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

AppCloseAttempt WinAppsPort::askToClose(const std::string& id, bool force) {
    if (isAppIdDenylisted(id) || id == DESKTOP_APP_ID) return AppCloseAttempt::Refused;
    DWORD err = 0;

    if (id != STEAM_APP_ID && id != PLAYNITE_APP_ID) {
        std::string dirLower;
        {
            std::lock_guard<std::mutex> lock(metaMtx_);
            if (const auto it = installDirsLower_.find(id); it != installDirsLower_.end()) {
                dirLower = it->second;
            }
        }
        if (dirLower.empty()) {
            return parseSteamAppIdString(id).has_value() ? AppCloseAttempt::AlreadyStopped
                                                         : AppCloseAttempt::Refused;
        }
        const std::vector<DWORD> pids = findWinGamePidsUnderDir(dirLower);
        if (pids.empty()) return AppCloseAttempt::AlreadyStopped;
        bool acted = false;
        if (!force) {
            for (const DWORD pid : pids) {
                EnumWindows(closePidWindowProc, static_cast<LPARAM>(pid));
                acted = true;
            }
        } else {
            for (const DWORD pid : pids) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
                if (h != nullptr) {
                    if (TerminateProcess(h, 1) != 0) acted = true;
                    CloseHandle(h);
                }
            }
        }
        armFastPoll(false);
        return acted ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
    }

    if (id == STEAM_APP_ID) {
        const std::string steamDir = resolveSteamDir();
        if (!isAppRunningNow(id)) {
            armFastPoll(true);
            return AppCloseAttempt::AlreadyStopped;
        }
        const std::vector<WinProcessIdentity> helpers =
            collectVerifiedProcesses(STEAM_HELPER_EXE, steamDir);
        if (!force) {
            const bool uriOk = tryOpenShellUri(utf8ToWide(STEAM_CLOSE_URI).c_str(), err);
            if (uriOk && waitForAppExit(id, GRACEFUL_URI_WAIT_MS)) {
                armFastPoll(true);
                return AppCloseAttempt::AlreadyStopped;
            }
            const size_t closedWindows = postCloseToVerifiedWindows(helpers, STEAM_BP_WINDOW_CLASS);
            armFastPoll(true);
            if (!isAppRunningNow(id)) return AppCloseAttempt::AlreadyStopped;
            return (uriOk || closedWindows > 0U) ? AppCloseAttempt::Requested
                                                 : AppCloseAttempt::Refused;
        }

        // Force close: WM_CLOSE with brief grace -> steam.exe -shutdown -> verified
        // TerminateProcess.
        const size_t closedWindows = postCloseToVerifiedWindows(helpers, STEAM_BP_WINDOW_CLASS);
        if (closedWindows > 0U && waitForAppExit(id, FORCE_WM_CLOSE_GRACE_MS)) {
            armFastPoll(true);
            return AppCloseAttempt::AlreadyStopped;
        }
        if (!steamDir.empty()) {
            const std::string steamExe = steamDir + "\\" + std::string(STEAM_MAIN_EXE);
            if (tryLaunchProcess(steamExe, STEAM_SHUTDOWN_ARGS, err) &&
                waitForAppExit(id, GRACEFUL_URI_WAIT_MS)) {
                armFastPoll(true);
                return AppCloseAttempt::AlreadyStopped;
            }
        }
        bool anyTerminated = false;
        for (const WinProcessIdentity& helper :
             collectVerifiedProcesses(STEAM_HELPER_EXE, steamDir)) {
            if (terminateVerifiedProcess(helper, STEAM_HELPER_EXE, steamDir)) anyTerminated = true;
        }
        if (isAppRunningNow(id)) {
            for (const WinProcessIdentity& mainSteam :
                 collectVerifiedProcesses(STEAM_MAIN_EXE, steamDir)) {
                if (terminateVerifiedProcess(mainSteam, STEAM_MAIN_EXE, steamDir)) {
                    anyTerminated = true;
                }
            }
        }
        armFastPoll(true);
        if (!isAppRunningNow(id)) return AppCloseAttempt::AlreadyStopped;
        return anyTerminated ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
    }

    if (id == PLAYNITE_APP_ID) {
        if (!isAppRunningNow(id)) {
            armFastPoll(false);
            return AppCloseAttempt::AlreadyStopped;
        }
        const std::string playniteExe = resolvePlayniteExe();
        const std::string playniteDir = winPathDirectory(playniteExe);
        const std::vector<WinProcessIdentity> targets =
            collectVerifiedProcesses(PLAYNITE_FULLSCREEN_EXE, playniteDir);
        if (!force) {
            const bool shutdownOk = tryLaunchProcess(playniteExe, PLAYNITE_SHUTDOWN_ARGS, err);
            if (shutdownOk && waitForAppExit(id, GRACEFUL_URI_WAIT_MS)) {
                armFastPoll(false);
                return AppCloseAttempt::AlreadyStopped;
            }
            const size_t closedWindows = postCloseToVerifiedWindows(targets, {});
            armFastPoll(false);
            if (!isAppRunningNow(id)) return AppCloseAttempt::AlreadyStopped;
            return (shutdownOk || closedWindows > 0U) ? AppCloseAttempt::Requested
                                                      : AppCloseAttempt::Refused;
        }

        // Force close: brief WM_CLOSE grace -> verified TerminateProcess.
        const size_t closedWindows = postCloseToVerifiedWindows(targets, {});
        if (closedWindows > 0U && waitForAppExit(id, FORCE_WM_CLOSE_GRACE_MS)) {
            armFastPoll(false);
            return AppCloseAttempt::AlreadyStopped;
        }
        bool anyTerminated = false;
        for (const WinProcessIdentity& target :
             collectVerifiedProcesses(PLAYNITE_FULLSCREEN_EXE, playniteDir)) {
            if (terminateVerifiedProcess(target, PLAYNITE_FULLSCREEN_EXE, playniteDir)) {
                anyTerminated = true;
            }
        }
        armFastPoll(false);
        if (!isAppRunningNow(id)) return AppCloseAttempt::AlreadyStopped;
        return anyTerminated ? AppCloseAttempt::Requested : AppCloseAttempt::Refused;
    }

    return AppCloseAttempt::Refused;
}

void WinAppsPort::cancelStart(const std::string& id, bool force) {
    if (isAppIdDenylisted(id) || id == DESKTOP_APP_ID) return;
    if (askToClose(id, force) == AppCloseAttempt::Refused) armFastPoll(id == STEAM_APP_ID);
}

WinAppsEvaluation WinAppsPort::refreshLocked(bool seedInitial) {
    const WinAppsSnapshot snap = collectSnapshot();
    const int64_t nowMs = steadyNowMs();
    const bool closingSteam = closingSteam_.load(std::memory_order_acquire) &&
                              nowMs < fastPollUntilMs_.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(mtx_);
    const bool seed = seedInitial && !seeded_;
    seeded_ = true;
    lastEval_ = evaluateWinAppsSnapshot(snap, steamHysteresis_, nowMs, seed, closingSteam);
    for (const WinAppEvaluation& app : lastEval_.details) {
        if (app.id == STEAM_APP_ID && !app.running) {
            closingSteam_.store(false, std::memory_order_release);
        }
    }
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
            const bool inFastPoll = nowMs < fastPollUntilMs_.load(std::memory_order_acquire);
            const bool closingSteam = closingSteam_.load(std::memory_order_acquire) && inFastPoll;
            DWORD waitMs = inFastPoll ? WIN_APPS_FAST_POLL_MS : WIN_APPS_WATCHDOG_POLL_MS;
            if (hasEvents) {
                waitMs = WIN_EVENT_COALESCE_MS;
            } else {
                std::optional<int64_t> nextTransition;
                const int64_t leaveMs =
                    closingSteam ? STEAM_CLOSING_LEAVE_HYSTERESIS_MS : STEAM_LEAVE_HYSTERESIS_MS;
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    nextTransition = hysteresisNextTransitionMs(steamHysteresis_,
                                                                STEAM_ENTER_HYSTERESIS_MS, leaveMs);
                }
                if (nextTransition) {
                    const int64_t remaining = *nextTransition - nowMs;
                    const DWORD maxWait =
                        inFastPoll ? WIN_APPS_FAST_POLL_MS : WIN_APPS_WATCHDOG_POLL_MS;
                    waitMs = remaining <= 1
                                 ? 1U
                                 : static_cast<DWORD>(std::min<int64_t>(remaining, maxWait));
                }
            }

            HANDLE handles[2 + MAX_TRACKED_PROCESSES] = {};
            DWORD handleCount = 0;
            handles[handleCount++] = stopEvent_;
            handles[handleCount++] = wakeEvent_;
            for (const TrackedProcess& tp : tracked) {
                if (handleCount < static_cast<DWORD>(std::size(handles))) {
                    handles[handleCount++] = tp.handle;
                }
            }

            const DWORD waitRes =
                MsgWaitForMultipleObjects(handleCount, handles, FALSE, waitMs, QS_ALLINPUT);
            if (waitRes == WAIT_OBJECT_0) break;
            if (waitRes == WAIT_OBJECT_0 + 1U) ResetEvent(wakeEvent_);

            // Hook messages arrived: loop back to drain and coalesce before re-scanning.
            if (waitRes == WAIT_OBJECT_0 + handleCount) continue;

            // Immediately close and drop any signaled exited process handle so a
            // zombie process still visible in a snapshot can never busy-spin the loop.
            if (waitRes >= WAIT_OBJECT_0 + 2U && waitRes < WAIT_OBJECT_0 + handleCount) {
                const auto idx = static_cast<size_t>(waitRes - (WAIT_OBJECT_0 + 2U));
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
