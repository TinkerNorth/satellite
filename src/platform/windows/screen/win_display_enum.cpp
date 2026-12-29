// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_display_enum.h"

#include "core/hex.h"
#include "core/screen/display_rect_mailbox.h"

#include <algorithm>
#include <cctype>

#ifdef _WIN32
#include "platform/windows/screen/win_com.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <dxgi1_6.h>

#include <cstring>
#include <cwchar>
#endif

namespace satellite::screen::win {

namespace {

std::string toLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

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

uint32_t fnv1a32(std::string_view bytes, uint32_t seed = 2166136261U) noexcept {
    uint32_t hash = seed;
    for (const char ch : bytes) {
        hash ^= static_cast<uint8_t>(ch);
        hash *= 16777619U;
    }
    return hash;
}

} // namespace

std::string computeStableDisplayId(uint32_t luidLow, int32_t luidHigh, uint32_t targetId,
                                   std::string_view gdiDeviceName) {
    uint32_t hash = 2166136261U;
    auto mixU32 = [&hash](uint32_t v) noexcept {
        for (uint32_t i = 0U; i < 4U; ++i) {
            hash ^= (v >> (i * 8U)) & 0xFFU;
            hash *= 16777619U;
        }
    };
    mixU32(luidLow);
    mixU32(static_cast<uint32_t>(luidHigh));
    mixU32(targetId);
    if (!gdiDeviceName.empty()) { hash = fnv1a32(toLowerAscii(gdiDeviceName), hash); }
    return "disp:" + hexEncodeBE32(hash);
}

std::string formatPrivacySafeDisplayLabel(size_t oneBasedIndex) {
    return "Display " + std::to_string(oneBasedIndex == 0U ? size_t{1} : oneBasedIndex);
}

VirtualDisplayDriverId classifyVirtualDisplayText(std::string_view adapterOrMonitorName) noexcept {
    if (adapterOrMonitorName.empty()) return VirtualDisplayDriverId::None;
    if (containsCaseInsensitive(adapterOrMonitorName, "satellitevdisplay") ||
        containsCaseInsensitive(adapterOrMonitorName, "satellitedisplay") ||
        containsCaseInsensitive(adapterOrMonitorName, "satellite display") ||
        containsCaseInsensitive(adapterOrMonitorName, "satellite virtual display") ||
        containsCaseInsensitive(adapterOrMonitorName, "satellitevd")) {
        return VirtualDisplayDriverId::Satellite;
    }
    if (containsCaseInsensitive(adapterOrMonitorName, "sudovda") ||
        containsCaseInsensitive(adapterOrMonitorName, "sudomaker")) {
        return VirtualDisplayDriverId::SudoVda;
    }
    if (containsCaseInsensitive(adapterOrMonitorName, "mttvdd") ||
        containsCaseInsensitive(adapterOrMonitorName, "virtual display driver") ||
        containsCaseInsensitive(adapterOrMonitorName, "iddsampledriver") ||
        containsCaseInsensitive(adapterOrMonitorName, "parsec virtual display") ||
        containsCaseInsensitive(adapterOrMonitorName, "parsec_vda")) {
        return VirtualDisplayDriverId::MttVdd;
    }
    return VirtualDisplayDriverId::None;
}

#ifdef _WIN32

namespace {

using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);

struct DxgiOutputMeta {
    std::wstring deviceName;
    HMONITOR monitor = nullptr;
    bool hdr10 = false;
    float maxLuminanceNits = 0.0f;
    std::string adapterDesc;
    uint32_t luidLow = 0U;
    int32_t luidHigh = 0;
};

std::vector<DxgiOutputMeta> queryDxgiOutputs() {
    std::vector<DxgiOutputMeta> out;
    const UniqueModule dxgiMod = loadSystem32Dll(L"dxgi.dll");
    if (!dxgiMod) return out;
    const auto createFactory =
        procAddress<CreateDXGIFactory1Fn>(dxgiMod.get(), "CreateDXGIFactory1");
    if (createFactory == nullptr) return out;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(createFactory(__uuidof(IDXGIFactory1), factory.vput())) || !factory) return out;

    for (UINT ai = 0U; true; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, adapter.put()) == DXGI_ERROR_NOT_FOUND || !adapter) break;
        DXGI_ADAPTER_DESC1 adesc{};
        if (FAILED(adapter->GetDesc1(&adesc))) continue;
        const std::string adapterName = wideToUtf8(adesc.Description);

        for (UINT oi = 0U; true; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, output.put()) == DXGI_ERROR_NOT_FOUND || !output) break;
            DXGI_OUTPUT_DESC odesc{};
            if (FAILED(output->GetDesc(&odesc)) || odesc.AttachedToDesktop == FALSE) continue;

            DxgiOutputMeta meta;
            meta.deviceName = odesc.DeviceName;
            meta.monitor = odesc.Monitor;
            meta.adapterDesc = adapterName;
            meta.luidLow = static_cast<uint32_t>(adesc.AdapterLuid.LowPart);
            meta.luidHigh = static_cast<int32_t>(adesc.AdapterLuid.HighPart);

            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), output6.vput())) &&
                output6) {
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                    meta.hdr10 = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                                  desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ||
                                  desc1.BitsPerColor >= 10U);
                    meta.maxLuminanceNits = desc1.MaxLuminance;
                }
            }
            out.push_back(std::move(meta));
        }
    }
    return out;
}

std::string queryTargetFriendlyName(LUID adapterId, UINT32 targetId) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME target;
    std::memset(&target, 0, sizeof(target));
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = adapterId;
    target.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) return {};
    return wideToUtf8(target.monitorFriendlyDeviceName);
}

std::wstring querySourceGdiName(LUID adapterId, UINT32 sourceId) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src;
    std::memset(&src, 0, sizeof(src));
    src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src.header.size = sizeof(src);
    src.header.adapterId = adapterId;
    src.header.id = sourceId;
    if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) return {};
    return src.viewGdiDeviceName;
}

std::string queryAdapterDevicePath(LUID adapterId) {
    DISPLAYCONFIG_ADAPTER_NAME name;
    std::memset(&name, 0, sizeof(name));
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = adapterId;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) return {};
    return wideToUtf8(name.adapterDevicePath);
}

} // namespace

std::vector<EnumeratedWinDisplay> enumerateWindowsDisplays() {
    std::vector<EnumeratedWinDisplay> out;
    const std::vector<DxgiOutputMeta> dxgiOutputs = queryDxgiOutputs();

    UINT32 numPaths = 0U;
    UINT32 numModes = 0U;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) != ERROR_SUCCESS ||
        numPaths == 0U) {
        return out;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(),
                           nullptr) != ERROR_SUCCESS) {
        return out;
    }
    paths.resize(numPaths);
    modes.resize(numModes);

    for (const auto& path : paths) {
        if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0U) continue;
        const std::wstring gdiNameW =
            querySourceGdiName(path.sourceInfo.adapterId, path.sourceInfo.id);
        const std::string gdiNameUtf8 = wideToUtf8(gdiNameW);
        const std::string friendly =
            queryTargetFriendlyName(path.targetInfo.adapterId, path.targetInfo.id);
        const std::string adapterPath = queryAdapterDevicePath(path.targetInfo.adapterId);

        EnumeratedWinDisplay item;
        item.gdiDeviceName = gdiNameW;
        item.adapterLuidLow = static_cast<uint32_t>(path.sourceInfo.adapterId.LowPart);
        item.adapterLuidHigh = static_cast<int32_t>(path.sourceInfo.adapterId.HighPart);
        item.targetId = path.targetInfo.id;
        item.sourceId = path.sourceInfo.id;

        if (path.sourceInfo.modeInfoIdx < modes.size() &&
            modes[path.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            const auto& sm = modes[path.sourceInfo.modeInfoIdx].sourceMode;
            item.descriptor.width = sm.width;
            item.descriptor.height = sm.height;
            item.posX = sm.position.x;
            item.posY = sm.position.y;
            item.descriptor.primary = (sm.position.x == 0 && sm.position.y == 0);
        }

        if (path.targetInfo.refreshRate.Denominator != 0U) {
            const uint32_t hz =
                path.targetInfo.refreshRate.Numerator / path.targetInfo.refreshRate.Denominator;
            if (hz >= 24U && hz <= 1000U) item.descriptor.refreshHz = hz;
        }

        VirtualDisplayDriverId vddId = classifyVirtualDisplayText(friendly);
        if (vddId == VirtualDisplayDriverId::None) {
            vddId = classifyVirtualDisplayText(adapterPath);
        }

        for (const auto& meta : dxgiOutputs) {
            if (!gdiNameW.empty() && meta.deviceName == gdiNameW) {
                item.monitor = meta.monitor;
                item.descriptor.hdr10 = meta.hdr10;
                item.maxLuminanceNits = meta.maxLuminanceNits;
                if (vddId == VirtualDisplayDriverId::None) {
                    vddId = classifyVirtualDisplayText(meta.adapterDesc);
                }
                break;
            }
        }

        item.virtualDriverId = vddId;
        item.descriptor.isVirtual = (vddId != VirtualDisplayDriverId::None);
        item.descriptor.id = computeStableDisplayId(item.adapterLuidLow, item.adapterLuidHigh,
                                                    item.targetId, gdiNameUtf8);
        item.descriptor.friendlyName = friendly.empty() ? gdiNameUtf8 : friendly;
        out.push_back(std::move(item));
    }

    // Order primary display first, then deterministic by ID, and stamp privacy-safe labels.
    std::stable_sort(out.begin(), out.end(),
                     [](const EnumeratedWinDisplay& a, const EnumeratedWinDisplay& b) {
                         if (a.descriptor.primary != b.descriptor.primary) {
                             return a.descriptor.primary;
                         }
                         if (a.descriptor.isVirtual != b.descriptor.isVirtual) {
                             return !a.descriptor.isVirtual;
                         }
                         return a.descriptor.id < b.descriptor.id;
                     });

    for (size_t i = 0U; i < out.size(); ++i) {
        out[i].descriptor.label = formatPrivacySafeDisplayLabel(i + 1U);
    }

    // Publish active display desktop rectangles into the lock-free seqlock table
    // for zero-lock multi-display pointer projection on ThreadRole::Pointer (SAT-P0-5).
    DisplayTopologySnapshot rectSnap;
    rectSnap.vdeskLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
    rectSnap.vdeskTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
    rectSnap.vdeskWidth = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    rectSnap.vdeskHeight = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    for (const auto& d : out) {
        if (d.descriptor.width == 0U || d.descriptor.height == 0U) continue;
        if (rectSnap.count >= MAX_DISPLAY_RECT_ENTRIES) break;
        DisplayRectEntry& e = rectSnap.entries[rectSnap.count++];
        e.displayKey = displayKeyFromId(d.descriptor.id);
        e.left = d.posX;
        e.top = d.posY;
        e.width = static_cast<int32_t>(d.descriptor.width);
        e.height = static_cast<int32_t>(d.descriptor.height);
        e.primary = d.descriptor.primary;
    }
    if (rectSnap.vdeskWidth <= 0 || rectSnap.vdeskHeight <= 0) {
        rectSnap.recomputeVirtualDesktopBounds();
    }
    globalDisplayRectTable().publish(rectSnap);

    return out;
}

std::vector<DisplayDescriptor> listWindowsDisplayDescriptors() {
    const std::vector<EnumeratedWinDisplay> detailed = enumerateWindowsDisplays();
    std::vector<DisplayDescriptor> out;
    out.reserve(detailed.size());
    for (const auto& d : detailed) out.push_back(d.descriptor);
    return out;
}

#endif

} // namespace satellite::screen::win
