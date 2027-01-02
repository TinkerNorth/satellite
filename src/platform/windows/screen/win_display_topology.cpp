// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/win_display_topology.h"

#include "core/file_util.h"
#include "core/hex.h"
#include "core/screen/display_strategy_policy.h"
#include "platform/windows/screen/win_display_enum.h"
#include "platform/windows/screen/win_journal_util.h"

#include <cfgmgr32.h>
#include <sodium.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <set>
#include <utility>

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
    out.resize(hex.size() / 2U);
    if (out.empty()) return true;
    size_t binLen = 0U;
    const char* hexEnd = nullptr;
    if (sodium_hex2bin(out.data(), out.size(), hex.data(), hex.size(), nullptr, &binLen, &hexEnd) !=
            0 ||
        binLen != out.size() || hexEnd != hex.data() + hex.size()) {
        out.clear();
        return false;
    }
    return true;
}

std::wstring querySourceGdiNameLocal(LUID adapterId, UINT32 sourceId) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src{
        {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(src), adapterId, sourceId}, {}};
    if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) return {};
    return src.viewGdiDeviceName;
}

} // namespace

WindowsDisplayTopologyPort::WindowsDisplayTopologyPort(
    std::shared_ptr<WinVirtualDisplayPool> vdisplay)
    : vdisplay_(std::move(vdisplay)),
      journalFile_(satelliteJournalPath(L"display_topology_journal.json"),
                   &serializeDisplayTopologyJournal, &parseDisplayTopologyJournal) {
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

std::string WindowsDisplayTopologyPort::currentBootId() {
    const int64_t nowSec = unixNowMs() / 1000LL;
    const auto upSec = static_cast<int64_t>(GetTickCount64() / 1000ULL);
    const int64_t bootEpoch = (nowSec > upSec) ? ((nowSec - upSec) / 60LL) : 0LL;
    return "win-boot-" + std::to_string(bootEpoch);
}

bool WindowsDisplayTopologyPort::isPidAlive(uint64_t pid) noexcept {
    return isWinPidAlive(static_cast<uint32_t>(pid));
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
    return recoverLocked(errorDetail);
}

bool WindowsDisplayTopologyPort::recoverLocked(std::string& errorDetail) {
    const auto found = journalFile_.read();
    if (!found.isRead) {
        errorDetail = "The journal of the displays cannot be read";
        return false;
    }
    if (!found.keptAs.empty()) {
        isRecovered_ = true;
        errorDetail =
            "The journal of the displays was damaged; it is kept: " + utf8FromPath(found.keptAs);
        return false;
    }
    if (!found.journal) {
        isRecovered_ = true;
        return true;
    }

    const bool alive = isPidAlive(found.journal->ownerPid);
    if (!shouldReplayDisplayJournal(*found.journal, GetCurrentProcessId(), alive,
                                    currentBootId())) {
        isRecovered_ = true;
        return true;
    }

    const bool ok =
        replayDisplayConfig(*found.journal, /*keepActiveVirtualDisplays=*/false, errorDetail);
    if (ok) {
        isRecovered_ = true;
        markCleanLocked();
        physicalBlanked_.store(false, std::memory_order_release);
    }
    return ok;
}

void WindowsDisplayTopologyPort::markCleanLocked() {
    savedJournal_.dirty = false;
    journalFile_.change([](DisplayTopologyJournal& journal) { journal.dirty = false; });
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

    if (!physicalBlanked_.load(std::memory_order_acquire)) {
        // The snapshot takes the place of what an earlier run may still have to put back.
        if (!isRecovered_) recoverLocked(errorDetail);
        if (!isRecovered_) return false;
        // Capture physical-only paths BEFORE blanking so restore never depends on stale virtual
        // displays.
        DisplayTopologyJournal snapshot{};
        if (!captureDisplayConfig(snapshot, /*stripVirtualPaths=*/true, errorDetail)) {
            return false;
        }
        snapshot.dirty = true;
        snapshot.ownerPid = GetCurrentProcessId();
        if (!journalFile_.change([&](DisplayTopologyJournal& journal) { journal = snapshot; })) {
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
        markCleanLocked();
        errorDetail = "No active virtual display in DisplayConfig; physical monitors kept on";
        return false;
    }

    UINT32 pathCount = 0U;
    UINT32 modeCount = 0U;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) !=
            ERROR_SUCCESS ||
        pathCount == 0U) {
        markCleanLocked();
        errorDetail = "GetDisplayConfigBufferSizes failed";
        return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        markCleanLocked();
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
        markCleanLocked();
        errorDetail = "Virtual display paths missing; physical monitors kept on";
        return false;
    }

    const LONG ret = SetDisplayConfig(static_cast<UINT32>(virtualOnly.size()), virtualOnly.data(),
                                      static_cast<UINT32>(modes.size()), modes.data(),
                                      static_cast<UINT32>(SDC_APPLY) |
                                          static_cast<UINT32>(SDC_USE_SUPPLIED_DISPLAY_CONFIG) |
                                          static_cast<UINT32>(SDC_ALLOW_CHANGES));
    if (ret != ERROR_SUCCESS) {
        markCleanLocked();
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

    DisplayTopologyJournal toReplay = savedJournal_;
    if (toReplay.rawWindowsPaths.empty()) {
        if (const auto found = journalFile_.read(); found.journal) toReplay = *found.journal;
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
    savedJournal_ = std::move(toReplay);
    markCleanLocked();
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
