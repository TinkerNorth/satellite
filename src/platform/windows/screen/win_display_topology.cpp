// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/win_display_topology.h"

#include "core/hex.h"
#include "core/screen/display_strategy_policy.h"
#include "platform/windows/screen/win_display_enum.h"

#include <cfgmgr32.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <set>

namespace satellite::screen::win {

namespace {

constexpr int RESTORE_HOTKEY_ID = 0x5352; // 'SR' (Satellite Restore)
constexpr UINT RESTORE_HOTKEY_MODS = static_cast<UINT>(MOD_CONTROL) | static_cast<UINT>(MOD_ALT) |
                                     static_cast<UINT>(MOD_SHIFT) | static_cast<UINT>(MOD_NOREPEAT);
constexpr UINT RESTORE_HOTKEY_VK = 'R';

int64_t unixNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool decodeHexBytes(const std::string& hex, std::vector<uint8_t>& out) {
    out.clear();
    if ((hex.size() & 1U) != 0U) return false;
    auto nibble = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    out.reserve(hex.size() / 2U);
    for (size_t i = 0U; i < hex.size(); i += 2U) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1U]);
        if (hi < 0 || lo < 0) {
            out.clear();
            return false;
        }
        out.push_back(
            static_cast<uint8_t>((static_cast<unsigned>(hi) << 4U) | static_cast<unsigned>(lo)));
    }
    return true;
}

std::wstring querySourceGdiNameLocal(LUID adapterId, UINT32 sourceId) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
    src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src.header.size = sizeof(src);
    src.header.adapterId = adapterId;
    src.header.id = sourceId;
    if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) return {};
    return src.viewGdiDeviceName;
}

} // namespace

WindowsDisplayTopologyPort::WindowsDisplayTopologyPort(
    std::shared_ptr<WinVirtualDisplayPool> vdisplay)
    : vdisplay_(std::move(vdisplay)) {
    hotkeyReadyEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    startRestoreHotkeyWatcher();
}

WindowsDisplayTopologyPort::~WindowsDisplayTopologyPort() {
    if (physicalBlanked_.load(std::memory_order_acquire)) {
        try {
            std::string err;
            (void)restorePhysicalMonitors(err);
        } catch (const std::exception&) {
            physicalBlanked_.store(false, std::memory_order_release);
        }
    }
    stopRestoreHotkeyWatcher();
}

void WindowsDisplayTopologyPort::setEmergencyRestoreCallback(std::function<void()> callback) {
    const std::lock_guard<TrackedMutex> lock(cbMtx_);
    emergencyRestoreCb_ = std::move(callback);
}

std::vector<DisplayDescriptor> WindowsDisplayTopologyPort::listDisplays() {
    return listWindowsDisplayDescriptors();
}

std::wstring WindowsDisplayTopologyPort::userJournalPath() {
    wchar_t base[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring dir = (len > 0U && len < MAX_PATH) ? std::wstring(base, len) : L".";
    dir += L"\\TinkerNorth";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\Satellite";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\display_topology_journal.json";
}

std::string WindowsDisplayTopologyPort::currentBootId() {
    const int64_t nowSec = unixNowMs() / 1000LL;
    const auto upSec = static_cast<int64_t>(GetTickCount64() / 1000ULL);
    const int64_t bootEpoch = (nowSec > upSec) ? ((nowSec - upSec) / 60LL) : 0LL;
    return "win-boot-" + std::to_string(bootEpoch);
}

bool WindowsDisplayTopologyPort::isPidAlive(uint64_t pid) noexcept {
    if (pid == 0ULL) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;
    const DWORD wait = WaitForSingleObject(h, 0U);
    CloseHandle(h);
    return wait == WAIT_TIMEOUT;
}

bool WindowsDisplayTopologyPort::atomicWriteFile(const std::wstring& path,
                                                 const std::string& data) {
    const std::wstring tmpPath = path + L".tmp";
    HANDLE f = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0U;
    const BOOL okW = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    const BOOL okF = okW != FALSE ? FlushFileBuffers(f) : FALSE;
    CloseHandle(f);
    if (okW == FALSE || written != data.size() || okF == FALSE) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool WindowsDisplayTopologyPort::readFileToString(const std::wstring& path, std::string& outData) {
    outData.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    constexpr LONGLONG MAX_TOPOLOGY_JOURNAL_BYTES = 4LL * 1024LL * 1024LL;
    if (GetFileSizeEx(f, &sz) == FALSE || sz.QuadPart <= 0 ||
        sz.QuadPart > MAX_TOPOLOGY_JOURNAL_BYTES) {
        CloseHandle(f);
        return false;
    }
    outData.resize(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0U;
    const BOOL ok =
        ReadFile(f, outData.data(), static_cast<DWORD>(outData.size()), &readBytes, nullptr);
    CloseHandle(f);
    if (ok == FALSE) {
        outData.clear();
        return false;
    }
    outData.resize(readBytes);
    return true;
}

size_t WindowsDisplayTopologyPort::countActivePhysicalDisplays() {
    const std::vector<EnumeratedWinDisplay> displays = enumerateWindowsDisplays();
    size_t physical = 0U;
    for (const auto& d : displays) {
        if (!d.descriptor.isVirtual) ++physical;
    }
    return physical;
}

bool WindowsDisplayTopologyPort::captureDisplayConfig(DisplayTopologyJournal& outJournal,
                                                      bool stripVirtualPaths,
                                                      std::string& errorDetail) {
    UINT32 pathCount = 0U;
    UINT32 modeCount = 0U;
    LONG ret = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
    if (ret != ERROR_SUCCESS || pathCount == 0U) {
        errorDetail = "GetDisplayConfigBufferSizes failed (" + std::to_string(ret) + ")";
        return false;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    ret = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                             modes.data(), nullptr);
    if (ret != ERROR_SUCCESS) {
        errorDetail = "QueryDisplayConfig failed (" + std::to_string(ret) + ")";
        return false;
    }
    paths.resize(pathCount);
    modes.resize(modeCount);

    const std::vector<EnumeratedWinDisplay> displays = enumerateWindowsDisplays();
    std::set<std::wstring> virtualGdiNames;
    outJournal.version = TOPOLOGY_JOURNAL_VERSION;
    outJournal.platform = "windows";
    outJournal.bootId = currentBootId();
    outJournal.startedAtMs = unixNowMs();
    outJournal.outputs.clear();

    for (const auto& d : displays) {
        if (d.descriptor.isVirtual) virtualGdiNames.insert(d.gdiDeviceName);
        if (stripVirtualPaths && d.descriptor.isVirtual) continue;
        JournalDisplayOutput item;
        item.id = d.descriptor.id;
        item.name = d.descriptor.friendlyName;
        item.enabled = true;
        item.primary = d.descriptor.primary;
        item.isVirtual = d.descriptor.isVirtual;
        item.width = d.descriptor.width;
        item.height = d.descriptor.height;
        item.refreshHz = d.descriptor.refreshHz;
        item.posX = d.posX;
        item.posY = d.posY;
        outJournal.outputs.push_back(std::move(item));
    }

    // SAT-P0-2: strip virtual display paths from the persisted journal so replaying
    // after crash/disconnect never tries to restore a departed virtual monitor.
    std::vector<DISPLAYCONFIG_PATH_INFO> keptPaths;
    keptPaths.reserve(paths.size());
    for (const auto& p : paths) {
        if (stripVirtualPaths) {
            const std::wstring gdi =
                querySourceGdiNameLocal(p.sourceInfo.adapterId, p.sourceInfo.id);
            if (!gdi.empty() && virtualGdiNames.contains(gdi)) continue;
        }
        keptPaths.push_back(p);
    }

    outJournal.rawWindowsPaths = hexEncode(reinterpret_cast<const uint8_t*>(keptPaths.data()),
                                           keptPaths.size() * sizeof(DISPLAYCONFIG_PATH_INFO));
    outJournal.rawWindowsModes = hexEncode(reinterpret_cast<const uint8_t*>(modes.data()),
                                           modes.size() * sizeof(DISPLAYCONFIG_MODE_INFO));
    return true;
}

bool WindowsDisplayTopologyPort::replayDisplayConfig(const DisplayTopologyJournal& journal,
                                                     bool keepActiveVirtualDisplays,
                                                     std::string& errorDetail) {
    // Wake display subsystem before topology mutation (Win11 24H2 dark-console safeguard).
    (void)SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

    for (const std::string& instId : journal.disabledDevnodeIds) {
        std::wstring wideId = utf8ToWide(instId);
        if (wideId.empty()) continue;
        DEVINST devInst = 0U;
        if (CM_Locate_DevNodeW(&devInst, wideId.data(), CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS) {
            (void)CM_Enable_DevNode(devInst, 0U);
        }
    }

    bool applied = false;
    // SAT-P0-2: when active virtual displays remain attached (e.g. multi-stream sibling
    // viewer still active), restore physical monitors with SDC_TOPOLOGY_EXTEND rather
    // than replaying a physical-only snapshot that would kill sibling virtual displays!
    if (keepActiveVirtualDisplays) {
        const LONG extRet = SetDisplayConfig(0U, nullptr, 0U, nullptr,
                                             static_cast<UINT32>(SDC_APPLY) |
                                                 static_cast<UINT32>(SDC_TOPOLOGY_EXTEND));
        applied = (extRet == ERROR_SUCCESS);
    }

    if (!applied && !keepActiveVirtualDisplays && !journal.rawWindowsPaths.empty() &&
        !journal.rawWindowsModes.empty()) {
        std::vector<uint8_t> pathBytes;
        std::vector<uint8_t> modeBytes;
        if (decodeHexBytes(journal.rawWindowsPaths, pathBytes) &&
            decodeHexBytes(journal.rawWindowsModes, modeBytes) && !pathBytes.empty() &&
            (pathBytes.size() % sizeof(DISPLAYCONFIG_PATH_INFO)) == 0U &&
            (modeBytes.size() % sizeof(DISPLAYCONFIG_MODE_INFO)) == 0U) {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathBytes.size() /
                                                       sizeof(DISPLAYCONFIG_PATH_INFO));
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeBytes.size() /
                                                       sizeof(DISPLAYCONFIG_MODE_INFO));
            std::memcpy(paths.data(), pathBytes.data(), pathBytes.size());
            std::memcpy(modes.data(), modeBytes.data(), modeBytes.size());

            const LONG ret =
                SetDisplayConfig(static_cast<UINT32>(paths.size()), paths.data(),
                                 static_cast<UINT32>(modes.size()), modes.data(),
                                 static_cast<UINT32>(SDC_APPLY) |
                                     static_cast<UINT32>(SDC_USE_SUPPLIED_DISPLAY_CONFIG) |
                                     static_cast<UINT32>(SDC_ALLOW_CHANGES) |
                                     static_cast<UINT32>(SDC_SAVE_TO_DATABASE));
            applied = (ret == ERROR_SUCCESS);
        }
    }

    if (!applied) {
        const LONG fbRet = SetDisplayConfig(0U, nullptr, 0U, nullptr,
                                            static_cast<UINT32>(SDC_APPLY) |
                                                static_cast<UINT32>(SDC_TOPOLOGY_EXTEND));
        applied = (fbRet == ERROR_SUCCESS);
    }

    // SAT-P0-2 MANDATORY POST-RESTORE VERIFICATION:
    // Never declare restore successful until QueryDisplayConfig proves >= 1 physical monitor
    // is active. If still 0, escalate through EXTEND -> CLONE emergency fallbacks.
    if (countActivePhysicalDisplays() == 0U) {
        (void)SetDisplayConfig(0U, nullptr, 0U, nullptr,
                               static_cast<UINT32>(SDC_APPLY) |
                                   static_cast<UINT32>(SDC_TOPOLOGY_EXTEND));
    }
    if (countActivePhysicalDisplays() == 0U) {
        (void)SetDisplayConfig(0U, nullptr, 0U, nullptr,
                               static_cast<UINT32>(SDC_APPLY) |
                                   static_cast<UINT32>(SDC_TOPOLOGY_CLONE));
    }
    if (countActivePhysicalDisplays() == 0U) {
        errorDetail = "Physical monitors remained inactive after SetDisplayConfig restore";
        return false;
    }
    return true;
}

bool WindowsDisplayTopologyPort::recoverFromDirtyJournalOnStartup(std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const std::wstring path = userJournalPath();
    std::string text;
    if (!readFileToString(path, text)) return true;

    const auto parsed = parseDisplayTopologyJournal(text);
    if (!parsed) return true;

    const bool alive = isPidAlive(parsed->ownerPid);
    if (!shouldReplayDisplayJournal(*parsed, GetCurrentProcessId(), alive, currentBootId())) {
        return true;
    }

    const bool ok = replayDisplayConfig(*parsed, /*keepActiveVirtualDisplays=*/false, errorDetail);
    if (ok) {
        DisplayTopologyJournal cleaned = *parsed;
        cleaned.dirty = false;
        (void)atomicWriteFile(path, serializeDisplayTopologyJournal(cleaned));
        physicalBlanked_.store(false, std::memory_order_release);
    }
    return ok;
}

bool WindowsDisplayTopologyPort::blankPhysicalMonitors(const std::string& virtualDisplayId,
                                                       std::string& errorDetail) {
    std::vector<std::string> ids;
    if (!virtualDisplayId.empty()) ids.push_back(virtualDisplayId);
    return blankPhysicalMonitorsList(ids, errorDetail);
}

bool WindowsDisplayTopologyPort::blankPhysicalMonitorsList(
    const std::vector<std::string>& activeVirtualDisplayIds, std::string& errorDetail) {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const uint64_t frames = virtualFramesDelivered_.load(std::memory_order_acquire);

    // Layer-1 invariant: never blank physical monitors until virtual display has delivered >= 1
    // frame.
    if (!canBlankPhysicalMonitors(true, true, true, !activeVirtualDisplayIds.empty(), frames)) {
        errorDetail = "Virtual display has not delivered a frame yet; physical monitors kept on";
        return false;
    }

    // Wake display before topology mutation (Win11 24H2 dark-console safeguard).
    (void)SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

    const std::wstring path = userJournalPath();
    if (!physicalBlanked_.load(std::memory_order_acquire)) {
        // Capture physical-only paths BEFORE blanking so restore never depends on stale virtual
        // displays.
        DisplayTopologyJournal snapshot{};
        if (!captureDisplayConfig(snapshot, /*stripVirtualPaths=*/true, errorDetail)) {
            return false;
        }
        snapshot.dirty = true;
        snapshot.ownerPid = GetCurrentProcessId();
        if (!atomicWriteFile(path, serializeDisplayTopologyJournal(snapshot))) {
            errorDetail = "Could not flush atomic display topology journal before blanking";
            return false;
        }
        savedJournal_ = snapshot;
    }

    // Session-1 SetDisplayConfig: preserve ALL active virtual displays in the pool at
    // non-overlapping horizontal positions while removing physical monitor paths.
    const std::vector<EnumeratedWinDisplay> enumerated = enumerateWindowsDisplays();
    std::set<std::wstring> keepVirtualGdis;
    for (const auto& d : enumerated) {
        if (!d.descriptor.isVirtual) continue;
        const std::string gdiUtf8 = wideToUtf8(d.gdiDeviceName);
        const bool explicitlyListed = std::any_of(
            activeVirtualDisplayIds.begin(), activeVirtualDisplayIds.end(),
            [&](const std::string& id) { return id == d.descriptor.id || id == gdiUtf8; });
        if (explicitlyListed || activeVirtualDisplayIds.empty()) {
            keepVirtualGdis.insert(d.gdiDeviceName);
        }
    }
    // Always preserve every virtual display currently active in DisplayConfig so no sibling
    // viewer loses its monitor.
    for (const auto& d : enumerated) {
        if (d.descriptor.isVirtual) keepVirtualGdis.insert(d.gdiDeviceName);
    }

    if (keepVirtualGdis.empty()) {
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path, serializeDisplayTopologyJournal(savedJournal_));
        errorDetail = "No active virtual display in DisplayConfig; physical monitors kept on";
        return false;
    }

    UINT32 pathCount = 0U;
    UINT32 modeCount = 0U;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) !=
            ERROR_SUCCESS ||
        pathCount == 0U) {
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path, serializeDisplayTopologyJournal(savedJournal_));
        errorDetail = "GetDisplayConfigBufferSizes failed";
        return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path, serializeDisplayTopologyJournal(savedJournal_));
        errorDetail = "QueryDisplayConfig failed";
        return false;
    }
    paths.resize(pathCount);
    modes.resize(modeCount);

    std::vector<DISPLAYCONFIG_PATH_INFO> virtualOnly;
    LONG nextX = 0;
    for (auto& p : paths) {
        const std::wstring gdi = querySourceGdiNameLocal(p.sourceInfo.adapterId, p.sourceInfo.id);
        if (!keepVirtualGdis.contains(gdi)) continue;
        if (p.sourceInfo.modeInfoIdx < modes.size() &&
            modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            auto& sm = modes[p.sourceInfo.modeInfoIdx].sourceMode;
            sm.position = {nextX, 0};
            nextX += static_cast<LONG>(std::max<UINT32>(sm.width, 640U));
        }
        virtualOnly.push_back(p);
    }

    if (virtualOnly.empty()) {
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path, serializeDisplayTopologyJournal(savedJournal_));
        errorDetail = "Virtual display paths missing; physical monitors kept on";
        return false;
    }

    const LONG ret = SetDisplayConfig(static_cast<UINT32>(virtualOnly.size()), virtualOnly.data(),
                                      static_cast<UINT32>(modes.size()), modes.data(),
                                      static_cast<UINT32>(SDC_APPLY) |
                                          static_cast<UINT32>(SDC_USE_SUPPLIED_DISPLAY_CONFIG) |
                                          static_cast<UINT32>(SDC_ALLOW_CHANGES));
    if (ret != ERROR_SUCCESS) {
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path, serializeDisplayTopologyJournal(savedJournal_));
        errorDetail = "SetDisplayConfig virtual-only topology failed (" + std::to_string(ret) + ")";
        return false;
    }

    physicalBlanked_.store(true, std::memory_order_release);
    (void)enumerateWindowsDisplays(); // refresh lock-free display rect table
    return true;
}

bool WindowsDisplayTopologyPort::restorePhysicalMonitors(std::string& errorDetail) {
    const bool hasActiveVirtual = vdisplay_ && !vdisplay_->activeDisplays().empty();
    return restorePhysicalMonitorsEx(errorDetail, hasActiveVirtual);
}

bool WindowsDisplayTopologyPort::restorePhysicalMonitorsEx(std::string& errorDetail,
                                                           bool keepActiveVirtualDisplays) {
    const std::lock_guard<TrackedMutex> lock(mtx_);

    const std::wstring path = userJournalPath();
    DisplayTopologyJournal toReplay = savedJournal_;
    if (toReplay.rawWindowsPaths.empty()) {
        std::string text;
        if (readFileToString(path, text)) {
            if (const auto parsed = parseDisplayTopologyJournal(text)) { toReplay = *parsed; }
        }
    }

    const bool needReplay = physicalBlanked_.load(std::memory_order_acquire) || toReplay.dirty ||
                            countActivePhysicalDisplays() == 0U;
    if (!needReplay) return true;

    const bool restored = replayDisplayConfig(toReplay, keepActiveVirtualDisplays, errorDetail);
    if (!restored) {
        // Keep physicalBlanked_ and journal.dirty TRUE so callers and startup recovery retry!
        return false;
    }

    physicalBlanked_.store(false, std::memory_order_release);
    toReplay.dirty = false;
    savedJournal_ = toReplay;
    (void)atomicWriteFile(path, serializeDisplayTopologyJournal(toReplay));
    (void)enumerateWindowsDisplays(); // refresh lock-free display rect table
    return true;
}

void WindowsDisplayTopologyPort::startRestoreHotkeyWatcher() {
    if (!hotkeyReadyEvent_) return;
    ResetEvent(hotkeyReadyEvent_.get());
    hotkeyStop_.store(false, std::memory_order_release);
    hotkeyThreadId_.store(0U, std::memory_order_release);
    hotkeyThread_ = std::thread([this]() { hotkeyThreadLoop(); });
    WaitForSingleObject(hotkeyReadyEvent_.get(), 2000U);
}

void WindowsDisplayTopologyPort::stopRestoreHotkeyWatcher() noexcept {
    hotkeyStop_.store(true, std::memory_order_release);
    if (hotkeyThread_.joinable()) {
        if (hotkeyReadyEvent_) WaitForSingleObject(hotkeyReadyEvent_.get(), 2000U);
        const DWORD tid = hotkeyThreadId_.load(std::memory_order_acquire);
        if (tid != 0U) { PostThreadMessageW(tid, WM_QUIT, 0, 0); }
        hotkeyThread_.join();
    }
    hotkeyThreadId_.store(0U, std::memory_order_release);
    hotkeyRegistered_.store(false, std::memory_order_release);
}

void WindowsDisplayTopologyPort::handleEmergencyHotkey() {
    std::string err;
    (void)restorePhysicalMonitorsEx(err, /*keepActiveVirtualDisplays=*/false);
    std::function<void()> cb;
    {
        const std::lock_guard<TrackedMutex> lock(cbMtx_);
        cb = emergencyRestoreCb_;
    }
    if (cb) cb();
}

void WindowsDisplayTopologyPort::hotkeyThreadLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    hotkeyThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

    const BOOL regOk =
        RegisterHotKey(nullptr, RESTORE_HOTKEY_ID, RESTORE_HOTKEY_MODS, RESTORE_HOTKEY_VK);
    hotkeyRegistered_.store(regOk != FALSE, std::memory_order_release);
    if (hotkeyReadyEvent_) SetEvent(hotkeyReadyEvent_.get());

    MSG msg{};
    while (!hotkeyStop_.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_HOTKEY && msg.wParam == static_cast<WPARAM>(RESTORE_HOTKEY_ID)) {
            handleEmergencyHotkey();
        }
    }

    if (regOk != FALSE) { UnregisterHotKey(nullptr, RESTORE_HOTKEY_ID); }
    hotkeyRegistered_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::win

#endif
