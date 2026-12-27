// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "topology_guard.h"

#include "core/hex.h"
#include "core/screen/display_strategy_policy.h"

#include <cfgmgr32.h>

#include <chrono>
#include <cstring>
#include <vector>

namespace satellite::vdisplay {

namespace {

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const wchar_t* s) {
    if (s == nullptr || s[0] == L'\0') return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n - 1, nullptr, nullptr);
    return out;
}

bool isVirtualMonitorFriendlyName(const std::string& name) noexcept {
    return name.find("Satellite") != std::string::npos ||
           name.find("SudoVDA") != std::string::npos ||
           name.find("Virtual Display") != std::string::npos ||
           name.find("Parsec") != std::string::npos;
}

std::string queryTargetFriendlyName(LUID adapterId, UINT32 targetId) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME targetName;
    std::memset(&targetName, 0, sizeof(targetName));
    targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    targetName.header.size = sizeof(targetName);
    targetName.header.adapterId = adapterId;
    targetName.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&targetName.header) != ERROR_SUCCESS) return {};
    return wideToUtf8(targetName.monitorFriendlyDeviceName);
}

std::string querySourceGdiName(LUID adapterId, UINT32 sourceId) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName;
    std::memset(&srcName, 0, sizeof(srcName));
    srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    srcName.header.size = sizeof(srcName);
    srcName.header.adapterId = adapterId;
    srcName.header.id = sourceId;
    if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) return {};
    return wideToUtf8(srcName.viewGdiDeviceName);
}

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

} // namespace

std::wstring BrokerTopologyGuard::journalFilePath() {
    wchar_t base[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    std::wstring dir = (len > 0U && len < MAX_PATH) ? std::wstring(base, len) : L"C:\\ProgramData";
    dir += L"\\TinkerNorth";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\Satellite";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\display_topology_journal.json";
}

std::string BrokerTopologyGuard::currentBootId() {
    // Stable within a single Windows boot session (boot time rounded to seconds).
    const int64_t nowSec = unixNowMs() / 1000LL;
    const int64_t upSec = static_cast<int64_t>(GetTickCount64() / 1000ULL);
    const int64_t bootEpoch = (nowSec > upSec) ? ((nowSec - upSec) / 60LL) : 0LL;
    return "win-boot-" + std::to_string(bootEpoch);
}

bool BrokerTopologyGuard::isPidAlive(uint64_t pid) noexcept {
    if (pid == 0ULL) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;
    const DWORD wait = WaitForSingleObject(h, 0U);
    CloseHandle(h);
    return wait == WAIT_TIMEOUT;
}

bool BrokerTopologyGuard::atomicWriteFile(const std::wstring& path, const std::string& data) {
    const std::wstring tmpPath = path + L".tmp";
    HANDLE f = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0U;
    const BOOL okWrite =
        WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    const BOOL okFlush = okWrite != FALSE ? FlushFileBuffers(f) : FALSE;
    CloseHandle(f);
    if (okWrite == FALSE || written != data.size() || okFlush == FALSE) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return MoveFileExW(tmpPath.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool BrokerTopologyGuard::readFileToString(const std::wstring& path, std::string& outData) {
    outData.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    constexpr LONGLONG MAX_BROKER_TOPOLOGY_BYTES = 4LL * 1024LL * 1024LL;
    if (GetFileSizeEx(f, &sz) == FALSE || sz.QuadPart <= 0 ||
        sz.QuadPart > MAX_BROKER_TOPOLOGY_BYTES) {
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

bool BrokerTopologyGuard::captureCurrentTopology(
    satellite::screen::DisplayTopologyJournal& outJournal, std::string& outError,
    int64_t& outCode) {
    UINT32 pathCount = 0U;
    UINT32 modeCount = 0U;
    LONG ret = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
    if (ret != ERROR_SUCCESS || pathCount == 0U) {
        outCode = ret;
        outError = "GetDisplayConfigBufferSizes failed";
        return false;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    ret = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                             modes.data(), nullptr);
    if (ret != ERROR_SUCCESS) {
        outCode = ret;
        outError = "QueryDisplayConfig failed";
        return false;
    }
    paths.resize(pathCount);
    modes.resize(modeCount);

    outJournal.version = satellite::screen::TOPOLOGY_JOURNAL_VERSION;
    outJournal.platform = "windows";
    outJournal.bootId = currentBootId();
    outJournal.startedAtMs = unixNowMs();
    outJournal.outputs.clear();

    for (const auto& p : paths) {
        satellite::screen::JournalDisplayOutput item;
        item.name = queryTargetFriendlyName(p.targetInfo.adapterId, p.targetInfo.id);
        item.id = querySourceGdiName(p.sourceInfo.adapterId, p.sourceInfo.id);
        item.enabled = (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0U;
        item.isVirtual = isVirtualMonitorFriendlyName(item.name);
        if (p.targetInfo.refreshRate.Denominator != 0U) {
            item.refreshHz =
                p.targetInfo.refreshRate.Numerator / p.targetInfo.refreshRate.Denominator;
        }
        if (p.sourceInfo.modeInfoIdx < modes.size() &&
            modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            const auto& sm = modes[p.sourceInfo.modeInfoIdx].sourceMode;
            item.width = sm.width;
            item.height = sm.height;
            item.posX = sm.position.x;
            item.posY = sm.position.y;
            item.primary = (sm.position.x == 0 && sm.position.y == 0);
        }
        outJournal.outputs.push_back(std::move(item));
    }

    outJournal.rawWindowsPaths = hexEncode(reinterpret_cast<const uint8_t*>(paths.data()),
                                           paths.size() * sizeof(DISPLAYCONFIG_PATH_INFO));
    outJournal.rawWindowsModes = hexEncode(reinterpret_cast<const uint8_t*>(modes.data()),
                                           modes.size() * sizeof(DISPLAYCONFIG_MODE_INFO));
    return true;
}

bool BrokerTopologyGuard::replaySavedTopology(
    const satellite::screen::DisplayTopologyJournal& journal, std::string& outError,
    int64_t& outCode) {
    // 1. Re-enable any monitor devnodes that were disabled via CM_Disable_DevNode.
    for (const std::string& instId : journal.disabledDevnodeIds) {
        std::wstring wideId = utf8ToWide(instId);
        if (wideId.empty()) continue;
        DEVINST devInst = 0U;
        if (CM_Locate_DevNodeW(&devInst, wideId.data(), CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS) {
            (void)CM_Enable_DevNode(devInst, 0U);
        }
    }

    // 2. Replay serialized DISPLAYCONFIG paths/modes if present and byte-aligned.
    bool applied = false;
    if (!journal.rawWindowsPaths.empty() && !journal.rawWindowsModes.empty()) {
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
            if (ret == ERROR_SUCCESS) {
                applied = true;
            } else {
                outCode = ret;
            }
        }
    }

    // 3. Guaranteed escape fallback: if saved paths failed, force Windows to extend
    //    across all connected physical displays so the PC is NEVER stranded black.
    if (!applied) {
        const LONG fbRet = SetDisplayConfig(0U, nullptr, 0U, nullptr,
                                            static_cast<UINT32>(SDC_APPLY) |
                                                static_cast<UINT32>(SDC_TOPOLOGY_EXTEND));
        if (fbRet != ERROR_SUCCESS) {
            outCode = fbRet;
            outError = "SetDisplayConfig restore and extend fallback both failed";
            return false;
        }
    }

    // 4. Post-restore verification: confirm at least one active physical display.
    satellite::screen::DisplayTopologyJournal verify{};
    std::string verifyErr;
    int64_t verifyCode = 0;
    if (captureCurrentTopology(verify, verifyErr, verifyCode) &&
        !satellite::screen::topologyHasActivePhysicalOutput(verify.outputs)) {
        (void)SetDisplayConfig(0U, nullptr, 0U, nullptr,
                               static_cast<UINT32>(SDC_APPLY) |
                                   static_cast<UINT32>(SDC_TOPOLOGY_CLONE));
    }
    return true;
}

bool BrokerTopologyGuard::recoverDirtyJournalOnStartup(std::string& outError) {
    const std::wstring path = journalFilePath();
    std::string text;
    if (!readFileToString(path, text)) return true;

    const auto parsed = satellite::screen::parseDisplayTopologyJournal(text);
    if (!parsed) return true;

    const bool alive = isPidAlive(parsed->ownerPid);
    if (!satellite::screen::shouldReplayDisplayJournal(*parsed, GetCurrentProcessId(), alive,
                                                       currentBootId())) {
        return true;
    }

    int64_t code = 0;
    if (!replaySavedTopology(*parsed, outError, code)) return false;

    satellite::screen::DisplayTopologyJournal cleaned = *parsed;
    cleaned.dirty = false;
    (void)atomicWriteFile(path, satellite::screen::serializeDisplayTopologyJournal(cleaned));
    blanked_ = false;
    return true;
}

bool BrokerTopologyGuard::blankPhysicalMonitors(uint64_t ownerPid,
                                                const std::string& virtualDisplayId,
                                                uint64_t virtualFramesDelivered,
                                                std::string& outError, int64_t& outCode) {
    // Layer-1 zero-black-screen invariant: refuse unless virtual display delivered >= 1 frame.
    if (!satellite::screen::canBlankPhysicalMonitors(true, true, true, !virtualDisplayId.empty(),
                                                     virtualFramesDelivered)) {
        outCode = static_cast<int64_t>(ERROR_NOT_READY);
        outError = "Refusing to blank physical monitors before virtual display delivers frames";
        return false;
    }

    if (blanked_) return true;

    // Wake console first so DWM keeps the virtual display swap-chain active.
    (void)SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

    satellite::screen::DisplayTopologyJournal snapshot{};
    if (!captureCurrentTopology(snapshot, outError, outCode)) return false;
    snapshot.dirty = true;
    snapshot.ownerPid = ownerPid;

    // Strict Layer-2 ordering: flush journal atomically to disk BEFORE touching topology!
    const std::wstring path = journalFilePath();
    if (!atomicWriteFile(path, satellite::screen::serializeDisplayTopologyJournal(snapshot))) {
        outCode = static_cast<int64_t>(GetLastError());
        outError = "Failed to flush atomic display topology journal before blanking";
        return false;
    }
    savedJournal_ = snapshot;

    // Build virtual-only path set from active DisplayConfig.
    UINT32 pathCount = 0U;
    UINT32 modeCount = 0U;
    LONG ret = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
    if (ret != ERROR_SUCCESS || pathCount == 0U) {
        outCode = ret;
        outError = "GetDisplayConfigBufferSizes failed during blanking";
        return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    ret = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                             modes.data(), nullptr);
    if (ret != ERROR_SUCCESS) {
        outCode = ret;
        outError = "QueryDisplayConfig failed during blanking";
        return false;
    }
    paths.resize(pathCount);
    modes.resize(modeCount);

    std::vector<DISPLAYCONFIG_PATH_INFO> virtualOnlyPaths;
    for (auto& p : paths) {
        const std::string friendly =
            queryTargetFriendlyName(p.targetInfo.adapterId, p.targetInfo.id);
        const std::string gdi = querySourceGdiName(p.sourceInfo.adapterId, p.sourceInfo.id);
        const bool isTargetVirtual = (!virtualDisplayId.empty() &&
                                      (gdi == virtualDisplayId || friendly == virtualDisplayId)) ||
                                     isVirtualMonitorFriendlyName(friendly);
        if (isTargetVirtual) {
            if (p.sourceInfo.modeInfoIdx < modes.size() &&
                modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                modes[p.sourceInfo.modeInfoIdx].sourceMode.position = {0, 0};
            }
            virtualOnlyPaths.push_back(p);
        }
    }

    if (virtualOnlyPaths.empty()) {
        // Never orphan zero displays: clear dirty journal and fail safely.
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path,
                              satellite::screen::serializeDisplayTopologyJournal(savedJournal_));
        outCode = static_cast<int64_t>(ERROR_NOT_FOUND);
        outError =
            "Virtual display path not found in active DisplayConfig; physical monitors kept on";
        return false;
    }

    ret = SetDisplayConfig(static_cast<UINT32>(virtualOnlyPaths.size()), virtualOnlyPaths.data(),
                           static_cast<UINT32>(modes.size()), modes.data(),
                           static_cast<UINT32>(SDC_APPLY) |
                               static_cast<UINT32>(SDC_USE_SUPPLIED_DISPLAY_CONFIG) |
                               static_cast<UINT32>(SDC_ALLOW_CHANGES));
    if (ret != ERROR_SUCCESS) {
        savedJournal_.dirty = false;
        (void)atomicWriteFile(path,
                              satellite::screen::serializeDisplayTopologyJournal(savedJournal_));
        outCode = ret;
        outError = "SetDisplayConfig virtual-only topology failed";
        return false;
    }

    blanked_ = true;
    return true;
}

bool BrokerTopologyGuard::restorePhysicalMonitors(std::string& outError, int64_t& outCode) {
    const std::wstring path = journalFilePath();
    satellite::screen::DisplayTopologyJournal toReplay = savedJournal_;
    if (toReplay.rawWindowsPaths.empty()) {
        std::string text;
        if (readFileToString(path, text)) {
            if (const auto parsed = satellite::screen::parseDisplayTopologyJournal(text)) {
                toReplay = *parsed;
            }
        }
    }

    if (!blanked_ && !toReplay.dirty) return true;

    const bool ok = replaySavedTopology(toReplay, outError, outCode);
    if (ok) {
        blanked_ = false;
        toReplay.dirty = false;
        savedJournal_ = toReplay;
        (void)atomicWriteFile(path, satellite::screen::serializeDisplayTopologyJournal(toReplay));
    }
    return ok;
}

} // namespace satellite::vdisplay

#endif
