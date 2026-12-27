// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/third_party_vdd.h"

#include <algorithm>
#include <cctype>

#ifdef _WIN32
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_display_enum.h"

#include <cfgmgr32.h>

#include <cstring>
#include <cwchar>
#endif

namespace satellite::screen::win {

namespace {

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0U; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0U; j < needle.size(); ++j) {
            const auto a = static_cast<unsigned char>(haystack[i + j]);
            const auto b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

int candidateRank(const ThirdPartyVddCandidate& c) noexcept {
    if (c.id == VirtualDisplayDriverId::None) return -1;
    int score = c.activeOnDesktop ? 100 : 0;
    if (c.id == VirtualDisplayDriverId::SudoVda) {
        score += 30;
    } else if (c.id == VirtualDisplayDriverId::MttVdd) {
        score += 20;
    }
    if (c.hdr10Supported) score += 5;
    return score;
}

} // namespace

VirtualDisplayDriverId classifyThirdPartyVdd(std::string_view deviceNameOrHardwareId) noexcept {
    if (deviceNameOrHardwareId.empty()) return VirtualDisplayDriverId::None;
    if (containsCaseInsensitive(deviceNameOrHardwareId, "sudovda") ||
        containsCaseInsensitive(deviceNameOrHardwareId, "sudomaker")) {
        return VirtualDisplayDriverId::SudoVda;
    }
    if (containsCaseInsensitive(deviceNameOrHardwareId, "mttvdd") ||
        containsCaseInsensitive(deviceNameOrHardwareId, "virtual display driver") ||
        containsCaseInsensitive(deviceNameOrHardwareId, "iddsampledriver") ||
        containsCaseInsensitive(deviceNameOrHardwareId, "parsec virtual display") ||
        containsCaseInsensitive(deviceNameOrHardwareId, "parsec_vda") ||
        containsCaseInsensitive(deviceNameOrHardwareId, "parsecvdd")) {
        return VirtualDisplayDriverId::MttVdd;
    }
    return VirtualDisplayDriverId::None;
}

ThirdPartyVddCandidate
pickBestThirdPartyVdd(const std::vector<ThirdPartyVddCandidate>& candidates) {
    ThirdPartyVddCandidate best{};
    int bestRank = -1;
    for (const auto& c : candidates) {
        const int r = candidateRank(c);
        if (r > bestRank) {
            bestRank = r;
            best = c;
        }
    }
    return best;
}

#ifdef _WIN32

namespace {

constexpr const wchar_t* DISPLAY_CLASS_GUID_W = L"{4d36e968-e325-11ce-bfc1-08002be10318}";

void scanPnpDisplayDrivers(std::vector<ThirdPartyVddCandidate>& out) {
    ULONG listChars = 0U;
    const ULONG flags = static_cast<ULONG>(CM_GETIDLIST_FILTER_CLASS) |
                        static_cast<ULONG>(CM_GETIDLIST_FILTER_PRESENT);
    if (CM_Get_Device_ID_List_SizeW(&listChars, DISPLAY_CLASS_GUID_W, flags) != CR_SUCCESS ||
        listChars <= 1U || listChars > 65536U) {
        return;
    }

    std::wstring multiSz(listChars, L'\0');
    if (CM_Get_Device_ID_ListW(DISPLAY_CLASS_GUID_W, multiSz.data(), listChars, flags) !=
        CR_SUCCESS) {
        return;
    }

    for (const wchar_t* p = multiSz.c_str(); *p != L'\0'; p += std::wcslen(p) + 1U) {
        const std::string instUtf8 = wideToUtf8(p);
        const VirtualDisplayDriverId id = classifyThirdPartyVdd(instUtf8);
        if (id == VirtualDisplayDriverId::None) continue;
        ThirdPartyVddCandidate cand;
        cand.id = id;
        cand.driverName = virtualDisplayDriverIdName(id);
        cand.deviceId = instUtf8;
        cand.activeOnDesktop = false;
        cand.maxRefreshHz = 240U;
        out.push_back(std::move(cand));
    }
}

bool findBestMatchingDevMode(const std::wstring& gdiName, uint32_t targetW, uint32_t targetH,
                             uint32_t targetHz, DEVMODEW& outMode) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    bool foundExactRes = false;
    uint32_t bestHzDiff = UINT32_MAX;

    for (DWORD idx = 0U; EnumDisplaySettingsW(gdiName.c_str(), idx, &dm) != FALSE; ++idx) {
        if (dm.dmBitsPerPel < 32U) continue;
        if (dm.dmPelsWidth == targetW && dm.dmPelsHeight == targetH) {
            const uint32_t hz = dm.dmDisplayFrequency;
            const uint32_t diff = (hz >= targetHz) ? (hz - targetHz) : (targetHz - hz);
            if (!foundExactRes || diff < bestHzDiff) {
                foundExactRes = true;
                bestHzDiff = diff;
                outMode = dm;
            }
        }
    }
    return foundExactRes;
}

} // namespace

ThirdPartyVddManager::~ThirdPartyVddManager() { stop(); }

std::vector<ThirdPartyVddCandidate> ThirdPartyVddManager::scanCandidates() const {
    std::vector<ThirdPartyVddCandidate> candidates;

    // 1. Inspect currently active desktop displays via QueryDisplayConfig + DXGI.
    const std::vector<EnumeratedWinDisplay> active = enumerateWindowsDisplays();
    for (const auto& disp : active) {
        VirtualDisplayDriverId id = classifyThirdPartyVdd(disp.descriptor.friendlyName);
        if (id == VirtualDisplayDriverId::None &&
            (disp.virtualDriverId == VirtualDisplayDriverId::SudoVda ||
             disp.virtualDriverId == VirtualDisplayDriverId::MttVdd)) {
            id = disp.virtualDriverId;
        }
        if (id == VirtualDisplayDriverId::None) continue;

        ThirdPartyVddCandidate cand;
        cand.id = id;
        cand.driverName = disp.descriptor.friendlyName;
        cand.deviceId = wideToUtf8(disp.gdiDeviceName);
        cand.displayId = disp.descriptor.id;
        cand.activeOnDesktop = true;
        cand.hdr10Supported = disp.descriptor.hdr10;
        cand.maxRefreshHz = std::max(disp.descriptor.refreshHz, 240U);
        candidates.push_back(std::move(cand));
    }

    // 2. Inspect Display adapters via EnumDisplayDevicesW (catches attached adapters).
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0U; EnumDisplayDevicesW(nullptr, i, &dd, 0U) != FALSE; ++i) {
        const std::string devStr = wideToUtf8(dd.DeviceString);
        const std::string devId = wideToUtf8(dd.DeviceID);
        VirtualDisplayDriverId id = classifyThirdPartyVdd(devStr);
        if (id == VirtualDisplayDriverId::None) id = classifyThirdPartyVdd(devId);
        if (id == VirtualDisplayDriverId::None) continue;

        ThirdPartyVddCandidate cand;
        cand.id = id;
        cand.driverName = devStr;
        cand.deviceId = wideToUtf8(dd.DeviceName);
        cand.activeOnDesktop = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0U;
        cand.maxRefreshHz = 240U;
        candidates.push_back(std::move(cand));
    }

    // 3. Read-only PnP enumeration for present but inactive 3rd-party VDDs.
    scanPnpDisplayDrivers(candidates);
    return candidates;
}

VirtualDisplayDriverInfo ThirdPartyVddManager::probeDriver() {
    VirtualDisplayDriverInfo info{};
    const ThirdPartyVddCandidate best = pickBestThirdPartyVdd(scanCandidates());
    if (best.id == VirtualDisplayDriverId::None) return info;

    info.id = best.id;
    info.installed = true;
    info.versionState = DriverVersionState::Unknown;
    info.inDriverEncode = false;
    info.maxRefreshHz = best.maxRefreshHz;
    return info;
}

VirtualDisplayState ThirdPartyVddManager::start(const VirtualDisplayStartSpec& spec,
                                                std::string& errorDetail) {
    stop();
    const ThirdPartyVddCandidate best = pickBestThirdPartyVdd(scanCandidates());
    if (best.id == VirtualDisplayDriverId::None) {
        errorDetail = "No signed third-party virtual display driver detected";
        return {};
    }
    if (!best.activeOnDesktop || best.deviceId.empty()) {
        errorDetail =
            "Third-party virtual display driver is installed but has no active desktop output";
        return {};
    }

    activeGdiName_ = utf8ToWide(best.deviceId);
    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    if (EnumDisplaySettingsW(activeGdiName_.c_str(), ENUM_CURRENT_SETTINGS, &cur) != FALSE) {
        savedMode_ = cur;
        hasSavedMode_ = true;
    }

    DEVMODEW desired{};
    const uint32_t targetW = std::max(spec.mode.width, VDISPLAY_MIN_WIDTH);
    const uint32_t targetH = std::max(spec.mode.height, VDISPLAY_MIN_HEIGHT);
    const uint32_t targetHz = std::max(spec.mode.virtualRefreshHz, 60U);

    if (findBestMatchingDevMode(activeGdiName_, targetW, targetH, targetHz, desired)) {
        desired.dmFields = static_cast<DWORD>(DM_PELSWIDTH) | static_cast<DWORD>(DM_PELSHEIGHT) |
                           static_cast<DWORD>(DM_DISPLAYFREQUENCY);
        const LONG stageRet = ChangeDisplaySettingsExW(
            activeGdiName_.c_str(), &desired, nullptr,
            static_cast<DWORD>(CDS_UPDATEREGISTRY) | static_cast<DWORD>(CDS_NORESET), nullptr);
        if (stageRet == DISP_CHANGE_SUCCESSFUL) {
            (void)ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0U, nullptr);
        }
    }

    DEVMODEW applied{};
    applied.dmSize = sizeof(applied);
    if (EnumDisplaySettingsW(activeGdiName_.c_str(), ENUM_CURRENT_SETTINGS, &applied) != FALSE) {
        state_.width = applied.dmPelsWidth;
        state_.height = applied.dmPelsHeight;
        state_.refreshHz = applied.dmDisplayFrequency > 0U ? applied.dmDisplayFrequency : 60U;
    } else {
        state_.width = targetW;
        state_.height = targetH;
        state_.refreshHz = targetHz;
    }

    state_.active = true;
    state_.driverId = best.id;
    state_.displayId = !best.displayId.empty() ? best.displayId : best.deviceId;
    state_.hdr10 = best.hdr10Supported && spec.mode.hdr10;
    return state_;
}

void ThirdPartyVddManager::stop() noexcept {
    if (hasSavedMode_ && !activeGdiName_.empty()) {
        savedMode_.dmFields = static_cast<DWORD>(DM_PELSWIDTH) | static_cast<DWORD>(DM_PELSHEIGHT) |
                              static_cast<DWORD>(DM_DISPLAYFREQUENCY);
        (void)ChangeDisplaySettingsExW(
            activeGdiName_.c_str(), &savedMode_, nullptr,
            static_cast<DWORD>(CDS_UPDATEREGISTRY) | static_cast<DWORD>(CDS_NORESET), nullptr);
        (void)ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0U, nullptr);
    }
    hasSavedMode_ = false;
    activeGdiName_.clear();
    state_ = {};
}

#endif

} // namespace satellite::screen::win
