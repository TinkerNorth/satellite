// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/dxgi_capture.h"

#include "platform/windows/screen/win_display_enum.h"

#include <d3d10.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>

namespace satellite::screen::win {

namespace {

using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
using D3D11CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                             const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                             D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

DisplayRotation rotationFromDxgi(DXGI_MODE_ROTATION rot) noexcept {
    switch (rot) {
    case DXGI_MODE_ROTATION_ROTATE90:
        return DisplayRotation::Rotate90;
    case DXGI_MODE_ROTATION_ROTATE180:
        return DisplayRotation::Rotate180;
    case DXGI_MODE_ROTATION_ROTATE270:
        return DisplayRotation::Rotate270;
    case DXGI_MODE_ROTATION_UNSPECIFIED:
    case DXGI_MODE_ROTATION_IDENTITY:
        break;
    }
    return DisplayRotation::Identity;
}

CaptureColorSpace colorSpaceFromDxgiFormat(DXGI_FORMAT format,
                                           CaptureColorSpace fallback) noexcept {
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) return CaptureColorSpace::ScRgbLinearFp16;
    if (format == DXGI_FORMAT_R10G10B10A2_UNORM) return CaptureColorSpace::Hdr10PqBt2020;
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM) {
        return CaptureColorSpace::SdrBgra8;
    }
    return fallback;
}

// Local ABI definition for DISPLAYCONFIG_SDR_WHITE_LEVEL (Windows 10 1803+)
// so MinGW-w64 and MSVC compile identically without newer SDK enum guards.
struct DisplayConfigSdrWhiteLevelAbi {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    ULONG sdrWhiteLevel; // 1000 = 80 nits (nits = sdrWhiteLevel * 80.0 / 1000.0)
};

constexpr int K_DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL = 11;

float queryMonitorSdrWhiteNits(const wchar_t* deviceName) noexcept {
    if (deviceName == nullptr || deviceName[0] == L'\0') return DEFAULT_SDR_WHITE_NITS;

    UINT32 numPaths = 0;
    UINT32 numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) != ERROR_SUCCESS ||
        numPaths == 0U) {
        return DEFAULT_SDR_WHITE_NITS;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(),
                           nullptr) != ERROR_SUCCESS) {
        return DEFAULT_SDR_WHITE_NITS;
    }

    for (UINT32 i = 0; i < numPaths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName;
        std::memset(&srcName, 0, sizeof(srcName));
        srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        srcName.header.size = sizeof(srcName);
        srcName.header.adapterId = paths[i].sourceInfo.adapterId;
        srcName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(srcName.viewGdiDeviceName, deviceName) != 0) continue;

        DisplayConfigSdrWhiteLevelAbi sdr;
        std::memset(&sdr, 0, sizeof(sdr));
        sdr.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(
            K_DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL);
        sdr.header.size = sizeof(sdr);
        sdr.header.adapterId = paths[i].targetInfo.adapterId;
        sdr.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&sdr.header) == ERROR_SUCCESS && sdr.sdrWhiteLevel > 0U) {
            const float nits = static_cast<float>(sdr.sdrWhiteLevel) * 0.08f;
            return std::clamp(nits, 80.0f, 1000.0f);
        }
        break;
    }
    return DEFAULT_SDR_WHITE_NITS;
}

uint32_t queryMonitorRefreshHz(const wchar_t* deviceName) noexcept {
    if (deviceName == nullptr || deviceName[0] == L'\0') return 60U;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(deviceName, ENUM_CURRENT_SETTINGS, &mode) == 0) return 60U;
    if (mode.dmDisplayFrequency < 24U || mode.dmDisplayFrequency > 500U) return 60U;
    return static_cast<uint32_t>(mode.dmDisplayFrequency);
}

WinAdapterInfo describeAdapter(IDXGIAdapter1* adapter, bool isDisplayOwner) {
    WinAdapterInfo info;
    if (adapter == nullptr) return info;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) return info;
    info.vendorId = desc.VendorId;
    info.deviceId = desc.DeviceId;
    info.luidLow = static_cast<uint32_t>(desc.AdapterLuid.LowPart);
    info.luidHigh = static_cast<int32_t>(desc.AdapterLuid.HighPart);
    info.name = wideToUtf8(desc.Description);
    info.isDisplayOwner = isDisplayOwner;
    info.isSoftwareAdapter = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U;

    LARGE_INTEGER umdVersion{};
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVersion))) {
        info.driverVersion = formatUmdVersion(static_cast<uint64_t>(umdVersion.QuadPart));
    }
    return info;
}

bool enableD3D11Multithread(ID3D11Device* device) noexcept {
    if (device == nullptr) return false;
    ComPtr<ID3D10Multithread> mt;
    if (FAILED(device->QueryInterface(__uuidof(ID3D10Multithread), mt.vput())) || !mt) return false;
    mt->SetMultithreadProtected(TRUE);
    return true;
}

bool createDeviceOnAdapter(HMODULE d3d11Module, IDXGIAdapter1* adapter,
                           ComPtr<ID3D11Device>& outDevice, ComPtr<ID3D11DeviceContext>& outContext,
                           std::string& errorDetail, int64_t& errorCode) {
    const auto createFn = procAddress<D3D11CreateDeviceFn>(d3d11Module, "D3D11CreateDevice");
    if (createFn == nullptr) {
        errorDetail = "D3D11CreateDevice missing from d3d11.dll";
        errorCode = ERROR_PROC_NOT_FOUND;
        return false;
    }

    constexpr std::array<D3D_FEATURE_LEVEL, 2> LEVELS = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    const UINT flagsWithVideo =
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL chosenLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = createFn(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flagsWithVideo, LEVELS.data(),
                          static_cast<UINT>(LEVELS.size()), D3D11_SDK_VERSION, outDevice.put(),
                          &chosenLevel, outContext.put());
    if (FAILED(hr)) {
        hr = createFn(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                      LEVELS.data(), static_cast<UINT>(LEVELS.size()), D3D11_SDK_VERSION,
                      outDevice.put(), &chosenLevel, outContext.put());
    }
    if (FAILED(hr) || !outDevice || !outContext) {
        errorDetail = "D3D11CreateDevice failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }
    // Pin transitive software rasterizer (d3d10warp.dll) when loaded on Basic
    // Display / headless VMs so its worker pool never runs after FreeLibrary.
    pinLoadedSystemDll(L"d3d10warp.dll");
    enableD3D11Multithread(outDevice.get());
    // LIVE-SAT-6: elevate GPU command-queue priority so HLSL color convert / encode
    // never stalls behind heavy 3D games. Best-effort (harmless if lacking privilege).
    ComPtr<IDXGIDevice> dxgiDev;
    if (SUCCEEDED(outDevice->QueryInterface(__uuidof(IDXGIDevice), dxgiDev.vput())) && dxgiDev) {
        (void)dxgiDev->SetGPUThreadPriority(7);
    }
    return true;
}

bool findTargetOutput(IDXGIFactory1* factory, std::string_view targetDisplayId,
                      ComPtr<IDXGIAdapter1>& outAdapter, ComPtr<IDXGIOutput>& outOutput,
                      WinDisplaySnapshot& outSnap, bool failIfTargetNotFound = false) {
    outSnap = {};
    ComPtr<IDXGIAdapter1> primaryAdapter;
    ComPtr<IDXGIOutput> primaryOutput;
    ComPtr<IDXGIAdapter1> fallbackAdapter;
    ComPtr<IDXGIOutput> fallbackOutput;

    std::wstring desiredGdiName;
    if (!targetDisplayId.empty()) {
        if (targetDisplayId.starts_with(R"(\\.\)")) {
            desiredGdiName = utf8ToWide(targetDisplayId);
        } else {
            for (const auto& d : enumerateWindowsDisplays()) {
                if (d.descriptor.id == targetDisplayId) {
                    desiredGdiName = d.gdiDeviceName;
                    break;
                }
            }
        }
    }

    for (UINT ai = 0; true; ai++) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT hr = factory->EnumAdapters1(ai, adapter.put());
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr) || !adapter) break;
        outSnap.allAdapters.push_back(describeAdapter(adapter.get(), false));

        for (UINT oi = 0; true; oi++) {
            ComPtr<IDXGIOutput> output;
            const HRESULT ohr = adapter->EnumOutputs(oi, output.put());
            if (ohr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(ohr) || !output) break;
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc)) || desc.AttachedToDesktop == FALSE) continue;

            if (!outOutput && !desiredGdiName.empty() && desiredGdiName == desc.DeviceName) {
                outAdapter = adapter;
                outOutput = output;
                outSnap.allAdapters.back().isDisplayOwner = true;
                outSnap.displayAdapter = outSnap.allAdapters.back();
            }

            const bool isPrimary =
                desc.DesktopCoordinates.left <= 0 && desc.DesktopCoordinates.right > 0 &&
                desc.DesktopCoordinates.top <= 0 && desc.DesktopCoordinates.bottom > 0;
            if (isPrimary && !primaryOutput) {
                primaryAdapter = adapter;
                primaryOutput = output;
            }
            if (!fallbackOutput) {
                fallbackAdapter = adapter;
                fallbackOutput = output;
            }
        }
    }

    if (!outOutput && !targetDisplayId.empty() && failIfTargetNotFound) { return false; }
    if (!outOutput && primaryOutput) {
        outAdapter = std::move(primaryAdapter);
        outOutput = std::move(primaryOutput);
    } else if (!outOutput && fallbackOutput) {
        outAdapter = std::move(fallbackAdapter);
        outOutput = std::move(fallbackOutput);
    }
    if (!outOutput || !outAdapter) return false;

    outSnap.displayAdapter = describeAdapter(outAdapter.get(), true);
    for (WinAdapterInfo& entry : outSnap.allAdapters) {
        if (entry.luidLow == outSnap.displayAdapter.luidLow &&
            entry.luidHigh == outSnap.displayAdapter.luidHigh) {
            entry.isDisplayOwner = true;
        }
    }

    DXGI_OUTPUT_DESC desc{};
    if (FAILED(outOutput->GetDesc(&desc))) return false;
    const LONG rawW = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
    const LONG rawH = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
    if (rawW <= 0 || rawH <= 0) return false;

    outSnap.hasDisplay = true;
    outSnap.monitor = desc.Monitor;
    outSnap.gdiDeviceName = desc.DeviceName;
    for (const auto& d : enumerateWindowsDisplays()) {
        if (d.gdiDeviceName == desc.DeviceName) {
            outSnap.displayId = d.descriptor.id;
            break;
        }
    }
    if (outSnap.displayId.empty()) {
        outSnap.displayId =
            computeStableDisplayId(outSnap.displayAdapter.luidLow, outSnap.displayAdapter.luidHigh,
                                   0U, wideToUtf8(desc.DeviceName));
    }
    outSnap.width = static_cast<uint32_t>(rawW);
    outSnap.height = static_cast<uint32_t>(rawH);
    outSnap.refreshHz = queryMonitorRefreshHz(desc.DeviceName);
    outSnap.sdrWhiteNits = queryMonitorSdrWhiteNits(desc.DeviceName);
    outSnap.rotation = rotationFromDxgi(desc.Rotation);

    ComPtr<IDXGIOutput6> output6;
    if (SUCCEEDED(outOutput->QueryInterface(__uuidof(IDXGIOutput6), output6.vput())) && output6) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output6->GetDesc1(&desc1))) {
            if (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                outSnap.colorSpace = CaptureColorSpace::Hdr10PqBt2020;
                outSnap.hdr10Supported = true;
            } else if (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
                outSnap.colorSpace = CaptureColorSpace::ScRgbLinearFp16;
                outSnap.hdr10Supported = true;
            } else if (desc1.BitsPerColor >= 10U) {
                outSnap.hdr10Supported = true;
            }
            if (desc1.MaxLuminance >= 250.0f && desc1.MaxLuminance <= 10000.0f) {
                outSnap.peakNits = desc1.MaxLuminance;
                outSnap.masteringMetadata.maxMasteringLuminance =
                    static_cast<uint32_t>(std::lround(desc1.MaxLuminance * 10000.0f));
                outSnap.masteringMetadata.maxContentLightLevel = static_cast<uint16_t>(
                    std::clamp<int>(static_cast<int>(std::lround(desc1.MaxLuminance)), 100, 10000));
            }
            if (desc1.MaxFullFrameLuminance >= 100.0f && desc1.MaxFullFrameLuminance <= 10000.0f) {
                outSnap.masteringMetadata.maxFrameAverageLightLevel =
                    static_cast<uint16_t>(std::clamp<int>(
                        static_cast<int>(std::lround(desc1.MaxFullFrameLuminance)), 100, 10000));
            }
        }
    }
    return true;
}

CursorShapeKind cursorKindFromDxgi(UINT type) noexcept {
    switch (type) {
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
        return CursorShapeKind::Monochrome;
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
        return CursorShapeKind::Color;
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
        return CursorShapeKind::MaskedColor;
    default:
        return CursorShapeKind::None;
    }
}

} // namespace

WinDisplaySnapshot probeDisplayById(std::string_view targetDisplayId, bool failIfTargetNotFound) {
    WinDisplaySnapshot snap;
    const UniqueModule dxgiMod = loadSystem32Dll(L"dxgi.dll");
    if (!dxgiMod) return snap;
    const auto createFactory =
        procAddress<CreateDXGIFactory1Fn>(dxgiMod.get(), "CreateDXGIFactory1");
    if (createFactory == nullptr) return snap;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(createFactory(__uuidof(IDXGIFactory1), factory.vput())) || !factory) return snap;

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    findTargetOutput(factory.get(), targetDisplayId, adapter, output, snap, failIfTargetNotFound);
    return snap;
}

WinDisplaySnapshot probePrimaryDisplay() { return probeDisplayById({}); }

bool createD3D11DeviceForAdapterLuid(uint32_t luidLow, int32_t luidHigh, UniqueModule& outD3D11Mod,
                                     ComPtr<ID3D11Device>& outDevice,
                                     ComPtr<ID3D11DeviceContext>& outContext,
                                     std::string& errorDetail, int64_t& errorCode) {
    outContext.reset();
    outDevice.reset();
    outD3D11Mod.reset();

    const UniqueModule dxgiMod = loadSystem32Dll(L"dxgi.dll");
    UniqueModule d3d11Mod = loadSystem32Dll(L"d3d11.dll");
    if (!dxgiMod || !d3d11Mod) {
        errorDetail = "dxgi.dll or d3d11.dll could not be loaded from System32";
        errorCode = static_cast<int64_t>(GetLastError());
        return false;
    }
    const auto createFactory =
        procAddress<CreateDXGIFactory1Fn>(dxgiMod.get(), "CreateDXGIFactory1");
    if (createFactory == nullptr) {
        errorDetail = "CreateDXGIFactory1 missing from dxgi.dll";
        errorCode = ERROR_PROC_NOT_FOUND;
        return false;
    }

    ComPtr<IDXGIFactory1> factory;
    const HRESULT hr = createFactory(__uuidof(IDXGIFactory1), factory.vput());
    if (FAILED(hr) || !factory) {
        errorDetail = "CreateDXGIFactory1 failed (" + hrHex(hr) + ")";
        errorCode = static_cast<int64_t>(hr);
        return false;
    }

    for (UINT i = 0; true; i++) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT ahr = factory->EnumAdapters1(i, adapter.put());
        if (ahr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(ahr) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        if (static_cast<uint32_t>(desc.AdapterLuid.LowPart) == luidLow &&
            static_cast<int32_t>(desc.AdapterLuid.HighPart) == luidHigh) {
            if (!createDeviceOnAdapter(d3d11Mod.get(), adapter.get(), outDevice, outContext,
                                       errorDetail, errorCode)) {
                return false;
            }
            outD3D11Mod = std::move(d3d11Mod);
            return true;
        }
    }
    errorDetail = "requested DXGI adapter LUID not found";
    errorCode = static_cast<int64_t>(DXGI_ERROR_NOT_FOUND);
    return false;
}

bool DxgiCapture::initialize(std::string& errorDetail, int64_t& errorCode,
                             std::string_view targetDisplayId, bool failIfTargetNotFound) {
    shutdown();
    targetDisplayId_ = std::string(targetDisplayId);

    // Declared before local COM objects so any failure releases factory/adapter/
    // output strictly before shutdown() unloads dxgiMod_ / d3d11Mod_.
    struct RollbackGuard {
        DxgiCapture* self = nullptr;
        ~RollbackGuard() {
            if (self != nullptr) self->shutdown();
        }
        void dismiss() noexcept { self = nullptr; }
    } rollback{this};

    dxgiMod_ = loadSystem32Dll(L"dxgi.dll");
    d3d11Mod_ = loadSystem32Dll(L"d3d11.dll");
    if (!dxgiMod_ || !d3d11Mod_) {
        errorDetail = "dxgi.dll or d3d11.dll could not be loaded from System32";
        errorCode = static_cast<int64_t>(GetLastError());
        return false;
    }

    const auto createFactory =
        procAddress<CreateDXGIFactory1Fn>(dxgiMod_.get(), "CreateDXGIFactory1");
    if (createFactory == nullptr) {
        errorDetail = "CreateDXGIFactory1 missing from dxgi.dll";
        errorCode = ERROR_PROC_NOT_FOUND;
        return false;
    }

    {
        ComPtr<IDXGIFactory1> factory;
        const HRESULT fhr = createFactory(__uuidof(IDXGIFactory1), factory.vput());
        if (FAILED(fhr) || !factory) {
            errorDetail = "CreateDXGIFactory1 failed (" + hrHex(fhr) + ")";
            errorCode = static_cast<int64_t>(fhr);
            return false;
        }

        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<IDXGIOutput> output;
        if (!findTargetOutput(factory.get(), targetDisplayId_, adapter, output, display_,
                              failIfTargetNotFound)) {
            errorDetail = "no active desktop display found";
            errorCode = static_cast<int64_t>(DXGI_ERROR_NOT_FOUND);
            return false;
        }

        if (!createDeviceOnAdapter(d3d11Mod_.get(), adapter.get(), device_, context_, errorDetail,
                                   errorCode)) {
            return false;
        }

        const HRESULT ohr = output->QueryInterface(__uuidof(IDXGIOutput1), output1_.vput());
        if (FAILED(ohr) || !output1_) {
            errorDetail = "IDXGIOutput1 unavailable (" + hrHex(ohr) + ")";
            errorCode = static_cast<int64_t>(ohr);
            return false;
        }
    }

    activeColorSpace_ = display_.colorSpace;
    // Pre-reserve 256x256 RGBA cursor shape buffer once on cold init.
    pointerShapeBuf_.reserve(size_t{256} * size_t{256} * size_t{4});
    // Keep device_ alive when DXGI DD fails with UNSUPPORTED so WGC fallback can reuse it.
    rollback.dismiss();
    return openDuplication(errorDetail, errorCode);
}

bool DxgiCapture::openDuplication(std::string& errorDetail, int64_t& errorCode) {
    duplication_.reset();
    if (!device_ || !output1_) {
        errorDetail = "DXGI device or output not ready";
        errorCode = static_cast<int64_t>(E_POINTER);
        return false;
    }

    // Prefer DuplicateOutput1 so HDR10 (R10G10B10A2) and scRGB (FP16) desktops capture cleanly.
    ComPtr<IDXGIOutput5> output5;
    if (SUCCEEDED(output1_->QueryInterface(__uuidof(IDXGIOutput5), output5.vput())) && output5) {
        constexpr std::array<DXGI_FORMAT, 3> FORMATS = {
            DXGI_FORMAT_R16G16B16A16_FLOAT,
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_B8G8R8A8_UNORM,
        };
        const HRESULT hr5 =
            output5->DuplicateOutput1(device_.get(), 0U, static_cast<UINT>(FORMATS.size()),
                                      FORMATS.data(), duplication_.put());
        if (SUCCEEDED(hr5) && duplication_) return true;
        if (hr5 == DXGI_ERROR_UNSUPPORTED || hr5 == E_ACCESSDENIED ||
            hr5 == DXGI_ERROR_SESSION_DISCONNECTED) {
            errorDetail = "DuplicateOutput1 failed (" + hrHex(hr5) + ")";
            errorCode = static_cast<int64_t>(hr5);
            return false;
        }
    }

    const HRESULT hr1 = output1_->DuplicateOutput(device_.get(), duplication_.put());
    if (FAILED(hr1) || !duplication_) {
        errorDetail = "DuplicateOutput failed (" + hrHex(hr1) + ")";
        errorCode = static_cast<int64_t>(hr1);
        return false;
    }
    return true;
}

bool DxgiCapture::ensureGpuCopyTexture(const D3D11_TEXTURE2D_DESC& srcDesc) {
    if (gpuCopyTex_ && gpuCopyDesc_.Width == srcDesc.Width &&
        gpuCopyDesc_.Height == srcDesc.Height && gpuCopyDesc_.Format == srcDesc.Format) {
        return true;
    }
    gpuCopyTex_.reset();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = srcDesc.Width;
    desc.Height = srcDesc.Height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = srcDesc.Format;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, gpuCopyTex_.put())) || !gpuCopyTex_) {
        return false;
    }
    gpuCopyDesc_ = desc;
    return true;
}

DxgiAcquiredFrame DxgiCapture::acquire(uint32_t timeoutMs) {
    DxgiAcquiredFrame out;
    out.rotation = display_.rotation;
    out.colorSpace = activeColorSpace_;
    out.sdrWhiteNits = display_.sdrWhiteNits;
    out.peakNits = display_.peakNits;
    out.cursor = cursor_;

    if (!duplication_) {
        out.event = DxgiEvent::AccessLost;
        return out;
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    const HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &info, resource.put());
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        out.event = DxgiEvent::TimeoutNoUpdate;
        return out;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        const WinDisplaySnapshot refreshed = probeDisplayById(targetDisplayId_);
        const bool geometryChanged =
            refreshed.hasDisplay &&
            (refreshed.width != display_.width || refreshed.height != display_.height ||
             refreshed.rotation != display_.rotation);
        out.event = geometryChanged ? DxgiEvent::ModeOrRotationChanged : DxgiEvent::AccessLost;
        out.errorCode = static_cast<int64_t>(hr);
        return out;
    }
    if (hr == E_ACCESSDENIED) {
        out.event = DxgiEvent::AccessDeniedSecureDesktop;
        out.errorCode = static_cast<int64_t>(hr);
        return out;
    }
    if (hr == DXGI_ERROR_SESSION_DISCONNECTED) {
        out.event = DxgiEvent::SessionDisconnected;
        out.errorCode = static_cast<int64_t>(hr);
        return out;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        out.event = DxgiEvent::DeviceRemoved;
        out.errorCode = static_cast<int64_t>(hr);
        return out;
    }
    if (hr == DXGI_ERROR_UNSUPPORTED) {
        out.event = DxgiEvent::UnsupportedFallbackWgc;
        out.errorCode = static_cast<int64_t>(hr);
        return out;
    }
    if (FAILED(hr)) {
        out.event = DxgiEvent::FatalError;
        out.errorCode = static_cast<int64_t>(hr);
        return out;
    }

    const auto now = std::chrono::steady_clock::now();
    bool hasDesktopImage = false;
    if (info.LastPresentTime.QuadPart != 0 && resource) {
        ComPtr<ID3D11Texture2D> desktopTex;
        if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), desktopTex.vput())) &&
            desktopTex) {
            D3D11_TEXTURE2D_DESC srcDesc{};
            desktopTex->GetDesc(&srcDesc);
            if (ensureGpuCopyTexture(srcDesc)) {
                context_->CopyResource(gpuCopyTex_.get(), desktopTex.get());
                activeColorSpace_ = colorSpaceFromDxgiFormat(srcDesc.Format, display_.colorSpace);
                hasDesktopImage = true;
            }
        }
    }

    if (info.LastMouseUpdateTime.QuadPart != 0) {
        cursor_.visible = info.PointerPosition.Visible != FALSE;
        cursor_.x = static_cast<int32_t>(info.PointerPosition.Position.x);
        cursor_.y = static_cast<int32_t>(info.PointerPosition.Position.y);

        if (info.PointerShapeBufferSize > 0U) {
            pointerShapeBuf_.resize(info.PointerShapeBufferSize);
            UINT required = 0U;
            DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
            const HRESULT shr = duplication_->GetFramePointerShape(
                info.PointerShapeBufferSize, pointerShapeBuf_.data(), &required, &shapeInfo);
            if (SUCCEEDED(shr)) {
                cursor_.kind = cursorKindFromDxgi(shapeInfo.Type);
                cursor_.width = shapeInfo.Width;
                cursor_.height = shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME
                                     ? shapeInfo.Height / 2U
                                     : shapeInfo.Height;
                pointerShapePitch_ = shapeInfo.Pitch;
                pointerShapeHeightRaw_ = shapeInfo.Height;
                out.cursorShapeChanged = true;
                out.cursorShapeKind = cursor_.kind;
                out.cursorShapeWidth = shapeInfo.Width;
                out.cursorShapeHeight = pointerShapeHeightRaw_;
                out.cursorShapePitch = pointerShapePitch_;
                out.cursorShapeBytes = std::span<const uint8_t>(pointerShapeBuf_.data(), required);
            }
        }
    }

    duplication_->ReleaseFrame();

    out.event = DxgiEvent::FrameAcquired;
    out.capturedAt = now;
    out.gpuTexture = gpuCopyTex_.get();
    out.width = gpuCopyDesc_.Width;
    out.height = gpuCopyDesc_.Height;
    out.colorSpace = activeColorSpace_;
    out.cursor = cursor_;
    out.freshPicture = hasDesktopImage || (gpuCopyTex_ && info.LastMouseUpdateTime.QuadPart != 0);
    return out;
}

bool DxgiCapture::reacquireDuplication(std::string& errorDetail, int64_t& errorCode) {
    duplication_.reset();
    output1_.reset();

    if (!dxgiMod_) { dxgiMod_ = loadSystem32Dll(L"dxgi.dll"); }
    if (!dxgiMod_) {
        errorDetail = "dxgi.dll could not be loaded from System32";
        errorCode = static_cast<int64_t>(GetLastError());
        return false;
    }
    const auto createFactory =
        procAddress<CreateDXGIFactory1Fn>(dxgiMod_.get(), "CreateDXGIFactory1");
    if (createFactory == nullptr) {
        errorDetail = "CreateDXGIFactory1 missing from dxgi.dll";
        errorCode = ERROR_PROC_NOT_FOUND;
        return false;
    }

    // Re-create IDXGIFactory1 and re-locate the primary output so monitor hotplug,
    // primary display switches, HDR toggles, and factory invalidations never reuse
    // a stale IDXGIOutput1 COM object.
    ComPtr<IDXGIFactory1> factory;
    const HRESULT fhr = createFactory(__uuidof(IDXGIFactory1), factory.vput());
    if (FAILED(fhr) || !factory) {
        errorDetail = "CreateDXGIFactory1 failed (" + hrHex(fhr) + ")";
        errorCode = static_cast<int64_t>(fhr);
        return false;
    }

    const uint32_t oldLuidLow = display_.displayAdapter.luidLow;
    const int32_t oldLuidHigh = display_.displayAdapter.luidHigh;

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    WinDisplaySnapshot refreshed;
    if (!findTargetOutput(factory.get(), targetDisplayId_, adapter, output, refreshed)) {
        errorDetail = "no active desktop display found during reacquire";
        errorCode = static_cast<int64_t>(DXGI_ERROR_NOT_FOUND);
        return false;
    }
    display_ = std::move(refreshed);
    activeColorSpace_ = display_.colorSpace;

    if (!device_ || display_.displayAdapter.luidLow != oldLuidLow ||
        display_.displayAdapter.luidHigh != oldLuidHigh) {
        // Target display moved to a different GPU adapter: signal device recreation
        // so the D3D11 device, converter, and encoder rebuild on the new adapter.
        errorDetail = "target display adapter changed during reacquire";
        errorCode = static_cast<int64_t>(DXGI_ERROR_DEVICE_REMOVED);
        return false;
    }

    const HRESULT ohr = output->QueryInterface(__uuidof(IDXGIOutput1), output1_.vput());
    if (FAILED(ohr) || !output1_) {
        errorDetail = "IDXGIOutput1 unavailable (" + hrHex(ohr) + ")";
        errorCode = static_cast<int64_t>(ohr);
        return false;
    }
    return openDuplication(errorDetail, errorCode);
}

bool DxgiCapture::recreateDevice(std::string& errorDetail, int64_t& errorCode) {
    const std::string savedTarget = targetDisplayId_;
    return initialize(errorDetail, errorCode, savedTarget);
}

void DxgiCapture::shutdown() noexcept {
    duplication_.reset();
    gpuCopyTex_.reset();
    gpuCopyDesc_ = {};
    output1_.reset();
    context_.reset();
    device_.reset();
    dxgiMod_.reset();
    d3d11Mod_.reset();
    cursor_ = {};
    pointerShapeBuf_.clear();
}

} // namespace satellite::screen::win

#endif
