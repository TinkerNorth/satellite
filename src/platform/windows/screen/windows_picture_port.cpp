// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/windows_picture_port.h"

#include "core/screen/display_rect_mailbox.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/amf_encoder.h"
#include "platform/windows/screen/mft_encoder.h"
#include "platform/windows/screen/nvenc_encoder.h"
#include "platform/windows/screen/vpl_encoder.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <roapi.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <vector>

namespace satellite::screen::win {

namespace {

using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE);

struct RtlOsVersionInfoW {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
};
using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);

uint32_t detectWindowsBuildNumber() noexcept {
    UniqueModule ntdll = loadSystem32Dll(L"ntdll.dll");
    if (ntdll) {
        auto* fn = procAddress<RtlGetVersionFn>(ntdll.get(), "RtlGetVersion");
        if (fn != nullptr) {
            RtlOsVersionInfoW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (fn(&vi) == 0 && vi.dwBuildNumber > 0UL) {
                return static_cast<uint32_t>(vi.dwBuildNumber);
            }
        }
    }
    return 19045U;
}

uint32_t maxRefDistanceForBackend(WinEncoderBackend backend) noexcept {
    switch (backend) {
    case WinEncoderBackend::Nvenc:
        return 32U;
    case WinEncoderBackend::Amf:
    case WinEncoderBackend::OneVpl:
        return 16U;
    case WinEncoderBackend::MftHardware:
    case WinEncoderBackend::MftSoftware:
    case WinEncoderBackend::None:
        break;
    }
    return 1U;
}

bool choiceSupportsHdr10(const WinEncoderChoice& choice) noexcept {
    for (uint8_t i = 0U; i < choice.encoderCount; ++i) {
        if (choice.encoders[i].codec == VideoCodec::Hevc && choice.encoders[i].hdr10) return true;
    }
    return false;
}

class ScopedMmcssGames {
  public:
    ScopedMmcssGames() {
        avrtMod_ = loadSystem32Dll(L"avrt.dll");
        if (avrtMod_) {
            auto* setFn = procAddress<AvSetMmThreadCharacteristicsWFn>(
                avrtMod_.get(), "AvSetMmThreadCharacteristicsW");
            revertFn_ = procAddress<AvRevertMmThreadCharacteristicsFn>(
                avrtMod_.get(), "AvRevertMmThreadCharacteristics");
            if (setFn != nullptr) {
                DWORD taskIdx = 0;
                taskHandle_ = setFn(L"Games", &taskIdx);
            }
        }
        if (taskHandle_ == nullptr) {
            const BOOL ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            if (ok == FALSE) {
                // Keep normal thread priority if OS rejects elevation.
            }
        }
    }

    ~ScopedMmcssGames() {
        if (taskHandle_ != nullptr && revertFn_ != nullptr) {
            const BOOL ok = revertFn_(taskHandle_);
            if (ok == FALSE) { taskHandle_ = nullptr; }
        }
    }

    ScopedMmcssGames(const ScopedMmcssGames&) = delete;
    ScopedMmcssGames& operator=(const ScopedMmcssGames&) = delete;

  private:
    UniqueModule avrtMod_;
    AvRevertMmThreadCharacteristicsFn revertFn_ = nullptr;
    HANDLE taskHandle_ = nullptr;
};

class ScopedPipelineApartment {
  public:
    ScopedPipelineApartment() noexcept {
        pinWindowsComMta();
        const HRESULT roHr = RoInitialize(RO_INIT_MULTITHREADED);
        if (SUCCEEDED(roHr)) {
            roOwned_ = true;
            return;
        }
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comOwned_ = SUCCEEDED(comHr);
    }

    ~ScopedPipelineApartment() {
        if (roOwned_) {
            RoUninitialize();
        } else if (comOwned_) {
            CoUninitialize();
        }
    }

    ScopedPipelineApartment(const ScopedPipelineApartment&) = delete;
    ScopedPipelineApartment& operator=(const ScopedPipelineApartment&) = delete;

  private:
    bool roOwned_ = false;
    bool comOwned_ = false;
};

uint32_t findAdapterDeviceId(const WinDisplaySnapshot& display, uint32_t luidLow,
                             int32_t luidHigh) noexcept {
    if (display.displayAdapter.luidLow == luidLow && display.displayAdapter.luidHigh == luidHigh) {
        return display.displayAdapter.deviceId;
    }
    for (const auto& a : display.allAdapters) {
        if (a.luidLow == luidLow && a.luidHigh == luidHigh) return a.deviceId;
    }
    return 0U;
}

std::unique_ptr<IWinVideoEncoder> createEncoderInstance(WinEncoderBackend backend) {
    switch (backend) {
    case WinEncoderBackend::Nvenc:
        return std::make_unique<NvencEncoder>();
    case WinEncoderBackend::Amf:
        return std::make_unique<AmfEncoder>();
    case WinEncoderBackend::OneVpl:
        return std::make_unique<VplEncoder>();
    case WinEncoderBackend::MftHardware:
        return std::make_unique<MftEncoder>(true);
    case WinEncoderBackend::MftSoftware:
        return std::make_unique<MftEncoder>(false);
    case WinEncoderBackend::None:
        break;
    }
    return nullptr;
}

bool probeAdapterBackends(const WinAdapterInfo& adapter,
                          std::vector<WinEncoderProbeResult>& probes) {
    if (adapter.isSoftwareAdapter) return false;
    UniqueModule d3d11Mod;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::string devErr;
    int64_t devCode = 0;
    if (!createD3D11DeviceForAdapterLuid(adapter.luidLow, adapter.luidHigh, d3d11Mod, dev, ctx,
                                         devErr, devCode)) {
        return false;
    }

    bool anyReady = false;
    const WinEncoderBackend native = nativeBackendForVendor(adapter.vendorId);
    if (native == WinEncoderBackend::Nvenc) {
        WinEncoderProbeResult r = probeNvencEncoder(adapter, dev.get());
        anyReady = anyReady || (r.status == WinProbeStatus::Ready);
        probes.push_back(std::move(r));
    } else if (native == WinEncoderBackend::Amf) {
        WinEncoderProbeResult r = probeAmfEncoder(adapter, dev.get());
        anyReady = anyReady || (r.status == WinProbeStatus::Ready);
        probes.push_back(std::move(r));
    } else if (native == WinEncoderBackend::OneVpl) {
        WinEncoderProbeResult r = probeVplEncoder(adapter, dev.get());
        anyReady = anyReady || (r.status == WinProbeStatus::Ready);
        probes.push_back(std::move(r));
    }

    WinEncoderProbeResult mftHw = probeMftHardwareEncoder(adapter, dev.get());
    anyReady = anyReady || (mftHw.status == WinProbeStatus::Ready);
    probes.push_back(std::move(mftHw));
    return anyReady;
}

bool supportsCodec(const WinEncoderProbeResult& p, VideoCodec codec, bool requireHdr10) noexcept {
    if (p.status != WinProbeStatus::Ready) return false;
    for (uint8_t i = 0; i < p.codecCount; ++i) {
        if (p.codecs[i].codec == codec && (!requireHdr10 || p.codecs[i].hdr10)) return true;
    }
    return false;
}

VirtualDisplayStartSpec buildVirtualDisplaySpec(const PictureStart& startSpec,
                                                DisplayStrategy targetStrategy,
                                                VirtualDisplayDriverId driverId,
                                                uint32_t windowsBuild, bool hdr10Active,
                                                const WinEncoderChoice& choice = {}) {
    uint32_t encMaxW = 0U;
    uint32_t encMaxH = 0U;
    const size_t encCount = std::min<size_t>(choice.encoderCount, choice.encoders.size());
    for (size_t i = 0U; i < encCount; ++i) {
        encMaxW = std::max(encMaxW, choice.encoders[i].maxWidth);
        encMaxH = std::max(encMaxH, choice.encoders[i].maxHeight);
    }

    VirtualDisplayModeRequest req;
    req.platform = HostPlatform::Windows;
    req.driverId = driverId;
    req.windowsBuild = windowsBuild;
    req.viewerDisplayWidth = startSpec.video.width;
    req.viewerDisplayHeight = startSpec.video.height;
    req.viewerDisplayRefreshHz = startSpec.video.fps;
    req.viewerCodecMaxWidth = std::max(startSpec.video.width, 3840U);
    req.viewerCodecMaxHeight = std::max(startSpec.video.height, 2160U);
    req.viewerCodecMaxFps = std::max(startSpec.video.fps, 240U);
    req.hostEncoderMaxWidth =
        encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : std::max(startSpec.video.width, 3840U);
    req.hostEncoderMaxHeight = encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U)
                                             : std::max(startSpec.video.height, 2160U);
    req.hostEncoderMaxFps = std::max(startSpec.video.fps, 240U);
    req.refreshMultiplier = startSpec.refreshMultiplier;
    req.hdr10Requested = hdr10Active;
    req.hdr10Supported = hdr10Active;

    VirtualDisplayStartSpec spec;
    spec.strategy = targetStrategy;
    spec.mode = computeVirtualDisplayMode(req);
    spec.clientIdentitySlot = startSpec.clientIdentitySlot;
    spec.clientSerial = vdisplayEdidSerial(startSpec.clientIdentitySlot);
    spec.cursorSeparate = startSpec.cursorChannel;
    return spec;
}

} // namespace

WindowsPicturePort::WindowsPicturePort(std::shared_ptr<WinVirtualDisplayPool> vdisplay,
                                       std::shared_ptr<WindowsDisplayTopologyPort> topology)
    : vdisplay_(vdisplay ? std::move(vdisplay) : std::make_shared<WinVirtualDisplayPool>()),
      topology_(topology ? std::move(topology)
                         : std::make_shared<WindowsDisplayTopologyPort>(vdisplay_)) {
    orderEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    startDoneEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    watcherReadyEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));

    if (topology_) {
        topology_->setEmergencyRestoreCallback([this]() {
            physicalRestoreOverride_.store(true, std::memory_order_release);
            invokeChangeCallback();
        });
    }
}

WindowsPicturePort::~WindowsPicturePort() {
    if (topology_) topology_->setEmergencyRestoreCallback(nullptr);
    stop();
    stopDisplayWatcher();
}

bool WindowsPicturePort::restorePhysicalDisplays() {
    physicalRestoreOverride_.store(true, std::memory_order_release);
    std::string err;
    const bool ok = topology_ ? topology_->restorePhysicalMonitors(err) : true;
    invokeChangeCallback();
    return ok;
}

void WindowsPicturePort::setChangeCallback(std::function<void()> changed) {
    stopDisplayWatcher();
    bool hasCallback = false;
    {
        const std::lock_guard<TrackedMutex> lk(changeCbMtx_);
        changeCallback_ = std::move(changed);
        hasCallback = static_cast<bool>(changeCallback_);
    }
    if (hasCallback) { startDisplayWatcher(); }
}

LRESULT CALLBACK WindowsPicturePort::displayWatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                                           LPARAM lParam) {
    if (msg == WM_DISPLAYCHANGE || msg == WM_DEVICECHANGE) {
        auto* port = reinterpret_cast<WindowsPicturePort*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (port != nullptr) port->invokeChangeCallback();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void WindowsPicturePort::invokeChangeCallback() {
    std::function<void()> cb;
    {
        const std::lock_guard<TrackedMutex> lk(changeCbMtx_);
        cb = changeCallback_;
    }
    if (cb) cb();
}

void WindowsPicturePort::startDisplayWatcher() {
    if (!watcherReadyEvent_) return;
    ResetEvent(watcherReadyEvent_.get());
    watcherStop_.store(false, std::memory_order_release);
    watcherThreadId_.store(0, std::memory_order_release);
    watcherThread_ = std::thread([this]() { watcherLoop(); });
    WaitForSingleObject(watcherReadyEvent_.get(), 2000);
}

void WindowsPicturePort::stopDisplayWatcher() noexcept {
    watcherStop_.store(true, std::memory_order_release);
    if (watcherThread_.joinable()) {
        if (watcherReadyEvent_) WaitForSingleObject(watcherReadyEvent_.get(), 2000);
        const DWORD tid = watcherThreadId_.load(std::memory_order_acquire);
        if (tid != 0U) { PostThreadMessageW(tid, WM_QUIT, 0, 0); }
        watcherThread_.join();
    }
    watcherThreadId_.store(0, std::memory_order_release);
}

void WindowsPicturePort::watcherLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    watcherThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

    static constexpr const wchar_t* CLASS_NAME = L"SatelliteDisplayWatchWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = &WindowsPicturePort::displayWatcherWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = CLASS_NAME;
    RegisterClassW(&wc);

    // Use a regular hidden top-level window (never HWND_MESSAGE): message-only
    // windows do not receive broadcast WM_DISPLAYCHANGE or WM_DEVICECHANGE.
    HWND hwnd = CreateWindowExW(0, CLASS_NAME, L"", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr,
                                wc.hInstance, nullptr);
    if (hwnd != nullptr) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    if (watcherReadyEvent_) SetEvent(watcherReadyEvent_.get());

    MSG msg{};
    while (!watcherStop_.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (hwnd != nullptr) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        DestroyWindow(hwnd);
    }
}

WindowsPicturePort::ProbeOutcome WindowsPicturePort::probeSystem(std::string_view targetDisplayId) {
    ProbeOutcome out;
    out.windowsBuild = detectWindowsBuildNumber();
    out.display = probeDisplayById(targetDisplayId);
    if (vdisplay_) out.vddInfo = vdisplay_->probeDriver();
    if (topology_) out.displays = topology_->listDisplays();

    WinEncoderChoiceInput input;
    input.displayPresent = out.display.hasDisplay || out.vddInfo.installed;
    input.displayAdapter = out.display.displayAdapter;

    if (shadersVerified_.load(std::memory_order_acquire)) {
        input.shadersCompiled = true;
    } else {
        input.shadersCompiled =
            D3D11Converter::probeShaders(input.shaderError, input.shaderErrorCode);
        if (input.shadersCompiled) shadersVerified_.store(true, std::memory_order_release);
    }

    if (input.displayPresent && input.shadersCompiled) {
        bool ownerHasHw = false;
        if (out.display.hasDisplay) {
            ownerHasHw = probeAdapterBackends(out.display.displayAdapter, input.probes);
        }
        if (!ownerHasHw) {
            for (const auto& adapter : out.display.allAdapters) {
                if ((out.display.hasDisplay && adapter.isDisplayOwner) ||
                    adapter.isSoftwareAdapter) {
                    continue;
                }
                probeAdapterBackends(adapter, input.probes);
            }
        }
        input.probes.push_back(probeMftSoftwareEncoder());
    }

    out.choice = chooseWindowsEncoder(input);
    out.probes = std::move(input.probes);
    return out;
}

PictureSupport WindowsPicturePort::support() {
    const ProbeOutcome probe = probeSystem();

    PictureSupport out;
    out.reason = probe.choice.reason;
    out.detail = probe.choice.detail;
    out.code = probe.choice.code;
    out.encoderName = probe.choice.encoderName;
    out.softwareEncoder = probe.choice.isSoftware;
    out.maxReferenceDistance = maxRefDistanceForBackend(probe.choice.backend);
    out.virtualDisplayDriver = probe.vddInfo;
    out.displays = probe.displays;
    out.blankPhysicalSupported = topology_ ? topology_->supportsBlankingPhysical() : false;
    out.physicalMonitorsBlanked = topology_ ? topology_->physicalMonitorsBlanked() : false;

    const bool vddHdr10 = probe.vddInfo.installed &&
                          probe.vddInfo.id == VirtualDisplayDriverId::Satellite &&
                          probe.windowsBuild >= WIN11_22H2_BUILD;
    out.hdr10Supported =
        choiceSupportsHdr10(probe.choice) && (probe.display.hdr10Supported || vddHdr10);

    if (probe.display.hasDisplay) {
        out.screen.width = probe.display.width;
        out.screen.height = probe.display.height;
        out.screen.refreshHz = probe.display.refreshHz;
    } else if (probe.vddInfo.installed) {
        out.screen.width = VDISPLAY_FALLBACK_WIDTH;
        out.screen.height = VDISPLAY_FALLBACK_HEIGHT;
        out.screen.refreshHz =
            std::min(probe.vddInfo.maxRefreshHz > 0U ? probe.vddInfo.maxRefreshHz : 60U, 240U);
    }
    out.screen.hdr10 = out.hdr10Supported;
    out.screen.encoderCount = probe.choice.encoderCount;
    out.screen.encoders = probe.choice.encoders;
    return out;
}

ID3D11Device* WindowsPicturePort::activeCaptureDevice() const noexcept {
    return fallbackDevice_ ? fallbackDevice_.get() : dxgi_.device();
}

ID3D11DeviceContext* WindowsPicturePort::activeCaptureContext() const noexcept {
    return fallbackContext_ ? fallbackContext_.get() : dxgi_.context();
}

bool WindowsPicturePort::initCrossAdapterTransfer(uint32_t targetLuidLow, int32_t targetLuidHigh,
                                                  uint32_t width, uint32_t height, bool p010,
                                                  std::string& errorDetail, int64_t& errorCode) {
    if (!createD3D11DeviceForAdapterLuid(targetLuidLow, targetLuidHigh, encodeD3D11Mod_,
                                         encodeDevice_, encodeContext_, errorDetail, errorCode)) {
        return false;
    }

    ID3D11Device* capDev = activeCaptureDevice();
    if (capDev == nullptr) {
        errorDetail = "Capture D3D11 device missing for cross-adapter transfer";
        errorCode = E_UNEXPECTED;
        return false;
    }

    const DXGI_FORMAT yuvFormat = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;

    // Prefer zero-CPU GPU cross-adapter transfer via SHARED_NTHANDLE + KEYEDMUTEX
    // before falling back to CPU staging readback.
    usingCrossSharedHandle_ = false;
    {
        D3D11_TEXTURE2D_DESC sharedDesc{};
        sharedDesc.Width = width;
        sharedDesc.Height = height;
        sharedDesc.MipLevels = 1;
        sharedDesc.ArraySize = 1;
        sharedDesc.Format = yuvFormat;
        sharedDesc.SampleDesc.Count = 1;
        sharedDesc.Usage = D3D11_USAGE_DEFAULT;
        sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sharedDesc.MiscFlags = static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED_NTHANDLE) |
                               static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);

        ComPtr<ID3D11Texture2D> sharedSrc;
        ComPtr<IDXGIResource1> dxgiRes;
        ComPtr<ID3D11Device1> encDev1;
        ComPtr<ID3D11Texture2D> sharedDst;
        ComPtr<IDXGIKeyedMutex> srcMutex;
        ComPtr<IDXGIKeyedMutex> dstMutex;
        HANDLE rawHandle = nullptr;

        // Same numeric value as GENERIC_ALL (0x10000000), spelled without MinGW's
        // __MSABI_LONG lowercase-l token paste inside SUCCEEDED().
        constexpr DWORD SHARED_HANDLE_ALL_ACCESS = 0x10000000UL;
        const HRESULT createSrcHr = capDev->CreateTexture2D(&sharedDesc, nullptr, sharedSrc.put());
        const HRESULT qiResHr =
            (SUCCEEDED(createSrcHr) && sharedSrc)
                ? sharedSrc->QueryInterface(__uuidof(IDXGIResource1), dxgiRes.vput())
                : E_FAIL;
        const HRESULT shareHr = (SUCCEEDED(qiResHr) && dxgiRes)
                                    ? dxgiRes->CreateSharedHandle(nullptr, SHARED_HANDLE_ALL_ACCESS,
                                                                  nullptr, &rawHandle)
                                    : E_FAIL;
        if (SUCCEEDED(shareHr) && rawHandle != nullptr &&
            SUCCEEDED(encodeDevice_->QueryInterface(__uuidof(ID3D11Device1), encDev1.vput())) &&
            encDev1 &&
            SUCCEEDED(encDev1->OpenSharedResource1(rawHandle, __uuidof(ID3D11Texture2D),
                                                   sharedDst.vput())) &&
            sharedDst &&
            SUCCEEDED(sharedSrc->QueryInterface(__uuidof(IDXGIKeyedMutex), srcMutex.vput())) &&
            srcMutex &&
            SUCCEEDED(sharedDst->QueryInterface(__uuidof(IDXGIKeyedMutex), dstMutex.vput())) &&
            dstMutex) {
            crossSharedHandle_.reset(rawHandle);
            crossSharedSrc_ = std::move(sharedSrc);
            crossSharedDst_ = std::move(sharedDst);
            crossSharedSrcMutex_ = std::move(srcMutex);
            crossSharedDstMutex_ = std::move(dstMutex);
            D3D11_TEXTURE2D_DESC localDstDesc{};
            localDstDesc.Width = width;
            localDstDesc.Height = height;
            localDstDesc.MipLevels = 1;
            localDstDesc.ArraySize = 1;
            localDstDesc.Format = yuvFormat;
            localDstDesc.SampleDesc.Count = 1;
            localDstDesc.Usage = D3D11_USAGE_DEFAULT;
            localDstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(encodeDevice_->CreateTexture2D(&localDstDesc, nullptr,
                                                         crossEncodeYuv_.put())) &&
                crossEncodeYuv_) {
                usingCrossSharedHandle_ = true;
                usingCrossAdapter_ = true;
                return true;
            }
            crossSharedDstMutex_.reset();
            crossSharedSrcMutex_.reset();
            crossSharedDst_.reset();
            crossSharedSrc_.reset();
            crossSharedHandle_.reset();
            rawHandle = nullptr;
        }
        if (rawHandle != nullptr) CloseHandle(rawHandle);
    }

    D3D11_TEXTURE2D_DESC stageDesc{};
    stageDesc.Width = width;
    stageDesc.Height = height;
    stageDesc.MipLevels = 1;
    stageDesc.ArraySize = 1;
    stageDesc.Format = yuvFormat;
    stageDesc.SampleDesc.Count = 1;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HRESULT hr = capDev->CreateTexture2D(&stageDesc, nullptr, crossStageRead_.put());
    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "CreateTexture2D(cross-adapter staging) failed (" + hrHex(hr) + ")";
        return false;
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    dstDesc.Width = width;
    dstDesc.Height = height;
    dstDesc.MipLevels = 1;
    dstDesc.ArraySize = 1;
    dstDesc.Format = yuvFormat;
    dstDesc.SampleDesc.Count = 1;
    dstDesc.Usage = D3D11_USAGE_DEFAULT;
    dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    hr = encodeDevice_->CreateTexture2D(&dstDesc, nullptr, crossEncodeYuv_.put());
    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "CreateTexture2D(cross-adapter YUV) failed (" + hrHex(hr) + ")";
        return false;
    }

    usingCrossAdapter_ = true;
    return true;
}

bool WindowsPicturePort::copyYuvAcrossAdapters() {
    ID3D11DeviceContext* capCtx = activeCaptureContext();
    if (capCtx == nullptr || !encodeContext_ || !crossEncodeYuv_ ||
        converter_.nv12Texture() == nullptr) {
        return false;
    }

    if (usingCrossSharedHandle_ && crossSharedSrc_ && crossSharedDst_ && crossSharedSrcMutex_ &&
        crossSharedDstMutex_) {
        if (FAILED(crossSharedSrcMutex_->AcquireSync(0ULL, 100U))) return false;
        capCtx->CopyResource(crossSharedSrc_.get(), converter_.nv12Texture());
        capCtx->Flush();
        crossSharedSrcMutex_->ReleaseSync(1ULL);
        if (FAILED(crossSharedDstMutex_->AcquireSync(1ULL, 100U))) return false;
        encodeContext_->CopyResource(crossEncodeYuv_.get(), crossSharedDst_.get());
        crossSharedDstMutex_->ReleaseSync(0ULL);
        return true;
    }

    if (!crossStageRead_) return false;
    capCtx->CopyResource(crossStageRead_.get(), converter_.nv12Texture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(capCtx->Map(crossStageRead_.get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    encodeContext_->UpdateSubresource(crossEncodeYuv_.get(), 0, nullptr, mapped.pData,
                                      mapped.RowPitch, 0);
    capCtx->Unmap(crossStageRead_.get(), 0);
    return true;
}

bool WindowsPicturePort::setupEncoderForChoice(const WinDisplaySnapshot& display,
                                               const WinEncoderChoice& choice,
                                               const std::vector<WinEncoderProbeResult>& probes,
                                               const PictureStart& what, bool useHdr10,
                                               std::string& errorDetail, int64_t& errorCode) {
    ID3D11Device* capDev = activeCaptureDevice();
    ID3D11DeviceContext* capCtx = activeCaptureContext();

    struct Candidate {
        WinEncoderBackend backend = WinEncoderBackend::None;
        bool crossAdapter = false;
        uint32_t luidLow = 0;
        int32_t luidHigh = 0;
        uint32_t deviceId = 0;
    };
    std::vector<Candidate> candidates;
    candidates.push_back(
        {choice.backend, choice.crossAdapter, choice.adapterLuidLow, choice.adapterLuidHigh,
         findAdapterDeviceId(display, choice.adapterLuidLow, choice.adapterLuidHigh)});

    // If the top hardware encoder fails at session-open time (e.g. consumer NVENC session cap),
    // try any other ready probe supporting the requested codec/bit-depth, then built-in software.
    const WinAdapterInfo& dispAdapter = display.displayAdapter;
    for (const auto& p : probes) {
        if (!supportsCodec(p, what.video.codec, useHdr10)) continue;
        if (p.backend == choice.backend && p.adapterLuidLow == choice.adapterLuidLow &&
            p.adapterLuidHigh == choice.adapterLuidHigh) {
            continue;
        }
        const bool isSw = p.backend == WinEncoderBackend::MftSoftware;
        const bool isCross = !isSw && (p.adapterLuidLow != dispAdapter.luidLow ||
                                       p.adapterLuidHigh != dispAdapter.luidHigh);
        candidates.push_back({p.backend, isCross, p.adapterLuidLow, p.adapterLuidHigh,
                              findAdapterDeviceId(display, p.adapterLuidLow, p.adapterLuidHigh)});
    }

    for (const auto& cand : candidates) {
        crossEncodeYuv_.reset();
        crossStageRead_.reset();
        encodeContext_.reset();
        encodeDevice_.reset();
        encodeD3D11Mod_.reset();
        usingCrossAdapter_ = false;

        ID3D11Device* encDev = capDev;
        ID3D11DeviceContext* encCtx = capCtx;
        ID3D11Texture2D* encYuv = converter_.nv12Texture();
        if (cand.crossAdapter && cand.backend != WinEncoderBackend::MftSoftware) {
            if (!initCrossAdapterTransfer(cand.luidLow, cand.luidHigh, what.video.width,
                                          what.video.height, useHdr10, errorDetail, errorCode)) {
                continue;
            }
            encDev = encodeDevice_.get();
            encCtx = encodeContext_.get();
            encYuv = crossEncodeYuv_.get();
        }

        auto candidateEncoder = createEncoderInstance(cand.backend);
        if (!candidateEncoder) continue;

        WinEncoderConfig cfg;
        cfg.codec = what.video.codec;
        cfg.width = what.video.width;
        cfg.height = what.video.height;
        cfg.fps = std::max<uint32_t>(what.video.fps, 1U);
        cfg.bitsPerSecond = what.bitsPerSecond;
        cfg.maxFrameBytes = what.maxFrameBytes;
        cfg.hdr10 = useHdr10;
        cfg.hdr10Metadata = display.masteringMetadata;
        cfg.enableLtr = true;
        cfg.device = encDev;
        cfg.context = encCtx;
        cfg.nv12Texture = encYuv;
        cfg.splitYTexture = converter_.splitYTexture();
        cfg.splitUvTexture = converter_.splitUvTexture();
        cfg.adapterLuidLow = cand.luidLow;
        cfg.adapterLuidHigh = cand.luidHigh;
        cfg.adapterDeviceId = cand.deviceId;

        if (candidateEncoder->initialize(cfg, errorDetail, errorCode)) {
            encoder_ = std::move(candidateEncoder);
            activeHdr10_ = encoder_->isHdr10();
            return true;
        }
    }

    return false;
}

bool WindowsPicturePort::initSatdisplayRingAndEncodePipeline(const ProbeOutcome& probe,
                                                             const VirtualDisplayHandleInfo& vinfo,
                                                             PictureStartResult& outRes) {
    cleanupCaptureAndEncodeOnly();
    activeCaptureTargetId_ = vinfo.displayId;
    activeDisplayKey_ = displayKeyFromId(vinfo.displayId);
    activeChoice_ = probe.choice;
    usingWgc_ = false;
    usingCrossAdapter_ = false;
    usingSatdisplayRing_ = false;

    std::string errDetail;
    int64_t errCode = 0;
    const uint32_t luidLow =
        vinfo.adapterLuidLow != 0U ? vinfo.adapterLuidLow : probe.display.displayAdapter.luidLow;
    const int32_t luidHigh =
        vinfo.adapterLuidLow != 0U ? vinfo.adapterLuidHigh : probe.display.displayAdapter.luidHigh;
    if (!createD3D11DeviceForAdapterLuid(luidLow, luidHigh, fallbackD3D11Mod_, fallbackDevice_,
                                         fallbackContext_, errDetail, errCode)) {
        return false;
    }

    // DWM may take a few hundred ms after IOCTL_CREATE to assign a swapchain to the new
    // SatelliteDisplay monitor; retry IOCTL_FRAMES_OPEN briefly.
    std::unique_ptr<satdisplay::RingReader> reader;
    for (int attempt = 0; attempt < 15 && !stopRequested_.load(std::memory_order_acquire);
         ++attempt) {
        reader = vdisplay_->openFrameRing(vinfo.handle, *fallbackDevice_.get(), errDetail);
        if (reader) break;
        if (!sleepInterruptible(40U)) {
            cleanupCaptureAndEncodeOnly();
            return false;
        }
    }
    if (!reader) {
        cleanupCaptureAndEncodeOnly();
        return false;
    }

    D3D11_TEXTURE2D_DESC capDesc{};
    capDesc.Width = reader->width();
    capDesc.Height = reader->height();
    capDesc.MipLevels = 1;
    capDesc.ArraySize = 1;
    capDesc.Format = reader->format();
    capDesc.SampleDesc.Count = 1;
    capDesc.Usage = D3D11_USAGE_DEFAULT;
    capDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(fallbackDevice_->CreateTexture2D(&capDesc, nullptr, ringCaptureTex_.put())) ||
        !ringCaptureTex_) {
        cleanupCaptureAndEncodeOnly();
        return false;
    }

    const bool codecHdr10 = [&] {
        const size_t encCount =
            std::min<size_t>(probe.choice.encoderCount, probe.choice.encoders.size());
        for (size_t i = 0U; i < encCount; ++i) {
            if (probe.choice.encoders[i].codec == activeStart_.video.codec) {
                return probe.choice.encoders[i].hdr10;
            }
        }
        return false;
    }();
    const bool wantHdr10 = activeStart_.video.hdr10 &&
                           (activeStart_.video.codec == VideoCodec::Hevc ||
                            activeStart_.video.codec == VideoCodec::Av1) &&
                           activeStart_.hdrMode != HdrMode::Sdr && codecHdr10;
    activeHdr10_ = false;
    if (!converter_.initialize(fallbackDevice_.get(), fallbackContext_.get(),
                               activeStart_.video.width, activeStart_.video.height, errDetail,
                               errCode, wantHdr10)) {
        cleanupCaptureAndEncodeOnly();
        return false;
    }

    WinDisplaySnapshot snap = probe.display;
    snap.width = reader->width();
    snap.height = reader->height();
    snap.refreshHz = vinfo.refreshHz;
    snap.hdr10Supported = vinfo.hdr10;
    snap.displayAdapter.luidLow = luidLow;
    snap.displayAdapter.luidHigh = luidHigh;
    if (!setupEncoderForChoice(snap, probe.choice, probe.probes, activeStart_, wantHdr10, errDetail,
                               errCode)) {
        cleanupCaptureAndEncodeOnly();
        return false;
    }

    satdisplayRing_ = std::move(reader);
    usingSatdisplayRing_ = true;
    outRes.started = true;
    outRes.reason = PictureReason::None;
    outRes.activeStrategy = activeStrategy_;
    outRes.displaySourceId = activeCaptureTargetId_;
    return true;
}

bool WindowsPicturePort::initDxgiCaptureAndEncodePipeline(const ProbeOutcome& probe,
                                                          std::string_view targetDisplayId,
                                                          PictureStartResult& outRes) {
    cleanupCaptureAndEncodeOnly();
    activeCaptureTargetId_ = std::string(targetDisplayId);
    activeDisplayKey_ = displayKeyFromId(targetDisplayId);
    activeChoice_ = probe.choice;
    usingWgc_ = false;
    usingCrossAdapter_ = false;
    usingSatdisplayRing_ = false;

    std::string errDetail;
    int64_t errCode = 0;

    // Newly attached virtual displays may take a short settle window for DWM
    // to publish the DXGI output.
    bool dxgiOk = false;
    const int maxAttempts = usingVirtualDisplay_ ? 10 : 1;
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        if (dxgi_.initialize(errDetail, errCode, targetDisplayId)) {
            dxgiOk = true;
            break;
        }
        if (attempt + 1 < maxAttempts) {
            if (!sleepInterruptible(50U)) return false;
        }
    }

    if (!dxgiOk) {
        if (errCode == static_cast<int64_t>(DXGI_ERROR_UNSUPPORTED) &&
            probe.display.monitor != nullptr) {
            // Reuse the D3D11 device DxgiCapture kept alive instead of creating a
            // second concurrent Basic-Display / WARP device on the same adapter.
            ID3D11Device* wgcDevice = dxgi_.device();
            ID3D11DeviceContext* wgcContext = dxgi_.context();
            if (wgcDevice == nullptr || wgcContext == nullptr) {
                dxgi_.shutdown();
                if (!createD3D11DeviceForAdapterLuid(
                        probe.display.displayAdapter.luidLow, probe.display.displayAdapter.luidHigh,
                        fallbackD3D11Mod_, fallbackDevice_, fallbackContext_, errDetail, errCode)) {
                    cleanupCaptureAndEncodeOnly();
                    outRes.started = false;
                    outRes.stage = PictureStage::Capture;
                    outRes.reason = PictureReason::GraphicsFailed;
                    outRes.detail = errDetail;
                    outRes.code = errCode;
                    return false;
                }
                wgcDevice = fallbackDevice_.get();
                wgcContext = fallbackContext_.get();
            }
            wgc_.setFrameArrivedEvent(orderEvent_.get());
            if (!wgc_.initialize(wgcDevice, wgcContext, probe.display.monitor, probe.display.width,
                                 probe.display.height, errDetail, errCode)) {
                cleanupCaptureAndEncodeOnly();
                outRes.started = false;
                outRes.stage = PictureStage::Capture;
                outRes.reason = PictureReason::GraphicsFailed;
                outRes.detail = errDetail;
                outRes.code = errCode;
                return false;
            }
            usingWgc_ = true;
        } else {
            cleanupCaptureAndEncodeOnly();
            outRes.started = false;
            outRes.stage = PictureStage::Capture;
            outRes.reason = (errCode == static_cast<int64_t>(DXGI_ERROR_NOT_FOUND))
                                ? PictureReason::NoDisplay
                                : PictureReason::GraphicsFailed;
            outRes.detail = errDetail;
            outRes.code = errCode;
            return false;
        }
    }

    const WinDisplaySnapshot& captureDisplay = usingWgc_ ? probe.display : dxgi_.display();
    const bool codecHdr10 = [&] {
        const size_t encCount =
            std::min<size_t>(probe.choice.encoderCount, probe.choice.encoders.size());
        for (size_t i = 0U; i < encCount; ++i) {
            if (probe.choice.encoders[i].codec == activeStart_.video.codec) {
                return probe.choice.encoders[i].hdr10;
            }
        }
        return false;
    }();
    bool wantHdr10 = activeStart_.video.hdr10 &&
                     (activeStart_.video.codec == VideoCodec::Hevc ||
                      activeStart_.video.codec == VideoCodec::Av1) &&
                     activeStart_.hdrMode != HdrMode::Sdr && codecHdr10;
    activeHdr10_ = false;

    ID3D11Device* capDev = activeCaptureDevice();
    ID3D11DeviceContext* capCtx = activeCaptureContext();
    if (!converter_.initialize(capDev, capCtx, activeStart_.video.width, activeStart_.video.height,
                               errDetail, errCode, wantHdr10)) {
        if (wantHdr10 && activeStart_.hdrMode == HdrMode::Auto) {
            wantHdr10 = false;
            if (!converter_.initialize(capDev, capCtx, activeStart_.video.width,
                                       activeStart_.video.height, errDetail, errCode, false)) {
                cleanupCaptureAndEncodeOnly();
                outRes.started = false;
                outRes.stage = PictureStage::Capture;
                outRes.reason = PictureReason::GraphicsFailed;
                outRes.detail = errDetail;
                outRes.code = errCode;
                return false;
            }
        } else {
            cleanupCaptureAndEncodeOnly();
            outRes.started = false;
            outRes.stage = PictureStage::Capture;
            outRes.reason = PictureReason::GraphicsFailed;
            outRes.detail = errDetail;
            outRes.code = errCode;
            return false;
        }
    }

    if (!setupEncoderForChoice(captureDisplay, probe.choice, probe.probes, activeStart_, wantHdr10,
                               errDetail, errCode)) {
        if (wantHdr10 && activeStart_.hdrMode == HdrMode::Auto) {
            converter_.shutdown();
            if (converter_.initialize(capDev, capCtx, activeStart_.video.width,
                                      activeStart_.video.height, errDetail, errCode, false) &&
                setupEncoderForChoice(captureDisplay, probe.choice, probe.probes, activeStart_,
                                      false, errDetail, errCode)) {
                outRes.started = true;
                outRes.reason = PictureReason::None;
                outRes.activeStrategy = activeStrategy_;
                outRes.displaySourceId = activeCaptureTargetId_;
                return true;
            }
        }
        cleanupCaptureAndEncodeOnly();
        outRes.started = false;
        outRes.stage = PictureStage::Encode;
        outRes.reason = PictureReason::GraphicsFailed;
        outRes.detail = errDetail;
        outRes.code = errCode;
        return false;
    }

    outRes.started = true;
    outRes.reason = PictureReason::None;
    outRes.activeStrategy = activeStrategy_;
    outRes.displaySourceId = activeCaptureTargetId_;
    return true;
}

bool WindowsPicturePort::initializePipelineOnThread(PictureStartResult& outRes) {
    outRes = {};
    const bool preservingVdisplay =
        reconfigurePreserveVdisplay_ && usingVirtualDisplay_ && vdisplay_ != nullptr;
    reconfigurePreserveVdisplay_ = false;
    physicalRestoreOverride_.store(false, std::memory_order_release);
    if (!preservingVdisplay && topology_) topology_->setVirtualFramesDelivered(0ULL);
    activeHdr10_ = false;
    if (!preservingVdisplay) {
        usingVirtualDisplay_ = false;
        usingSatdisplayRing_ = false;
        activeVirtualHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
        activeVirtualDisplayId_.clear();
    }

    // Safety invariant (SAT-P0-2): NEVER unplug a virtual display while physical monitors
    // remain blanked; restore physical monitors BEFORE departing the last virtual display!
    const auto teardownVirtualDisplaySafely = [&]() {
        if (topology_) {
            topology_->setVirtualFramesDelivered(0ULL);
            if (topology_->physicalMonitorsBlanked()) {
                std::string restoreErr;
                (void)topology_->restorePhysicalMonitorsEx(restoreErr,
                                                           /*keepActiveVirtualDisplays=*/false);
            }
        }
        if (vdisplay_) vdisplay_->stopVirtualDisplay();
        usingVirtualDisplay_ = false;
        usingSatdisplayRing_ = false;
        activeVirtualHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
        activeVirtualDisplayId_.clear();
    };

    const ProbeOutcome probe = probeSystem(activeStart_.physicalDisplayId);
    if (probe.choice.reason != PictureReason::None) {
        if (preservingVdisplay) teardownVirtualDisplaySafely();
        outRes.started = false;
        outRes.stage = (probe.choice.reason == PictureReason::NoDisplay) ? PictureStage::Capture
                                                                         : PictureStage::Encode;
        outRes.reason = probe.choice.reason;
        outRes.detail = probe.choice.detail;
        outRes.code = probe.choice.code;
        return false;
    }

    DisplayStrategyProbe sp;
    sp.platform = HostPlatform::Windows;
    sp.windowsBuild = probe.windowsBuild;
    sp.satelliteVddInstalled =
        probe.vddInfo.installed && probe.vddInfo.id == VirtualDisplayDriverId::Satellite;
    sp.satelliteVddHealthy = sp.satelliteVddInstalled;
    sp.satelliteVddInDriverEncode = sp.satelliteVddInstalled && probe.vddInfo.inDriverEncode;
    sp.satelliteVddCaptureOnly = sp.satelliteVddInstalled;
    sp.thirdPartyVddId =
        (probe.vddInfo.installed && probe.vddInfo.id != VirtualDisplayDriverId::Satellite)
            ? probe.vddInfo.id
            : VirtualDisplayDriverId::None;
    sp.thirdPartyVddAvailable = (sp.thirdPartyVddId != VirtualDisplayDriverId::None);
    sp.physicalDisplayAvailable = probe.display.hasDisplay;
    sp.encoderAvailable = (probe.choice.reason == PictureReason::None);
    sp.hostDisplayHdr10 = probe.display.hdr10Supported ||
                          (sp.satelliteVddInstalled && probe.windowsBuild >= WIN11_22H2_BUILD);
    sp.hostEncoderHdr10 = choiceSupportsHdr10(probe.choice);
    sp.blankPhysicalSupported = topology_ ? topology_->supportsBlankingPhysical() : false;
    blankPhysicalSupported_ = sp.blankPhysicalSupported;

    DisplayStrategyRequest sr;
    sr.configured = activeStart_.displayStrategy;
    sr.matchClientMode = activeStart_.matchClientMode;
    sr.refreshMultiplier = activeStart_.refreshMultiplier;
    sr.blankPhysicalMonitors = activeStart_.blankPhysicalMonitors;
    sr.hdrMode = activeStart_.hdrMode;
    sr.viewerSupportsHdr10 = activeStart_.video.hdr10;

    const DisplayStrategyDecision decision = resolveDisplayStrategy(sp, sr);
    if (decision.failed) {
        if (preservingVdisplay) teardownVirtualDisplaySafely();
        outRes.started = false;
        outRes.stage = PictureStage::Capture;
        outRes.reason =
            (decision.reason == StrategyReason::NoDisplay)
                ? PictureReason::NoDisplay
                : ((decision.reason == StrategyReason::NoEncoder) ? PictureReason::NoEncoder
                                                                  : PictureReason::GraphicsFailed);
        outRes.detail =
            std::string("Display strategy unavailable: ") + strategyReasonName(decision.reason);
        outRes.code = static_cast<int64_t>(E_FAIL);
        return false;
    }

    activeStrategy_ = decision.active;

    // Fast Path 2 in-place reconfigure: update the mounted virtual display mode without
    // unplugging it, then rebuild only capture + encoder surfaces (including HDR10 <-> SDR).
    if (preservingVdisplay && isVirtualDisplayStrategy(decision.active) && vdisplay_) {
        const VirtualDisplayStartSpec vspec =
            buildVirtualDisplaySpec(activeStart_, decision.active, decision.virtualDriverId,
                                    probe.windowsBuild, decision.hdr10Active, probe.choice);
        std::string vErr;
        if (vdisplay_->updateVirtualDisplayMode(vspec, vErr)) {
            const auto hinfo = vdisplay_->info(activeVirtualHandle_);
            if (hinfo && hinfo->driverId == VirtualDisplayDriverId::Satellite &&
                initSatdisplayRingAndEncodePipeline(probe, *hinfo, outRes)) {
                return true;
            }
            if (initDxgiCaptureAndEncodePipeline(probe, activeVirtualDisplayId_, outRes)) {
                return true;
            }
        }
        teardownVirtualDisplaySafely();
    } else if (preservingVdisplay) {
        teardownVirtualDisplaySafely();
    }

    // Path A/B: Virtual display (SatelliteDisplay Protocol 1.2 zero-copy FrameRing with
    // seamless DXGI capture fallback, or signed 3rd-party VDD + DXGI capture).
    if (isVirtualDisplayStrategy(activeStrategy_) && vdisplay_) {
        const VirtualDisplayStartSpec vspec = buildVirtualDisplaySpec(
            activeStart_, DisplayStrategy::VirtualCapture, decision.virtualDriverId,
            probe.windowsBuild, decision.hdr10Active, probe.choice);
        std::string vErr;
        const VirtualDisplayState vstate = vdisplay_->startVirtualDisplay(vspec, vErr);
        if (vstate.active) {
            usingVirtualDisplay_ = true;
            activeVirtualDisplayId_ = vstate.displayId;
            activeVirtualHandle_ = vdisplay_->primarySingleHandle();
            const auto hinfo = vdisplay_->info(activeVirtualHandle_);
            if (hinfo && hinfo->driverId == VirtualDisplayDriverId::Satellite &&
                initSatdisplayRingAndEncodePipeline(probe, *hinfo, outRes)) {
                return true;
            }
            if (initDxgiCaptureAndEncodePipeline(probe, activeVirtualDisplayId_, outRes)) {
                return true;
            }
            teardownVirtualDisplaySafely();
        } else {
            outRes.detail = vErr;
        }
        if (activeStart_.displayStrategy == DisplayStrategy::VirtualCapture ||
            activeStart_.displayStrategy == DisplayStrategy::VirtualDriverEncode) {
            outRes.started = false;
            outRes.stage = PictureStage::Capture;
            outRes.reason = PictureReason::GraphicsFailed;
            if (outRes.detail.empty()) { outRes.detail = "Virtual display capture start failed"; }
            if (outRes.code == 0) outRes.code = static_cast<int64_t>(E_FAIL);
            return false;
        }
        activeStrategy_ = DisplayStrategy::PhysicalMirror;
    }

    // Path C: Physical monitor mirror (primary or user-selected physicalDisplayId).
    return initDxgiCaptureAndEncodePipeline(probe, activeStart_.physicalDisplayId, outRes);
}

void WindowsPicturePort::requestChangeCallbackAsync() noexcept {
    ctrlChangeNotifyRequested_.store(true, std::memory_order_release);
    if (controlEvent_) SetEvent(controlEvent_.get());
}

void WindowsPicturePort::startControlWorker() {
    stopControlWorker();
    controlEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    ctrlStop_.store(false, std::memory_order_release);
    ctrlBlankRequested_.store(false, std::memory_order_release);
    ctrlChangeNotifyRequested_.store(false, std::memory_order_release);
    if (controlEvent_) {
        controlThread_ = std::thread([this]() { controlWorkerLoop(); });
    }
}

void WindowsPicturePort::stopControlWorker() noexcept {
    ctrlStop_.store(true, std::memory_order_release);
    if (controlEvent_) SetEvent(controlEvent_.get());
    if (controlThread_.joinable()) controlThread_.join();
    controlEvent_.reset();
}

void WindowsPicturePort::controlWorkerLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    while (!ctrlStop_.load(std::memory_order_acquire)) {
        // P2-3: true event-driven INFINITE wait (0 Hz idle wakeups when nothing is requested).
        if (controlEvent_) { WaitForSingleObject(controlEvent_.get(), INFINITE); }
        if (ctrlStop_.load(std::memory_order_acquire)) break;

        if (ctrlBlankRequested_.exchange(false, std::memory_order_acq_rel)) {
            if (topology_ && !ctrlVirtualDisplayId_.empty() &&
                !physicalRestoreOverride_.load(std::memory_order_acquire)) {
                std::string blankErr;
                std::vector<std::string> activeIds;
                if (vdisplay_) {
                    for (const auto& d : vdisplay_->activeDisplays()) {
                        if (!d.displayId.empty()) activeIds.push_back(d.displayId);
                    }
                }
                if (activeIds.empty()) activeIds.push_back(ctrlVirtualDisplayId_);
                if (topology_->blankPhysicalMonitorsList(activeIds, blankErr)) {
                    invokeChangeCallback();
                }
            }
        }
        if (ctrlChangeNotifyRequested_.exchange(false, std::memory_order_acq_rel)) {
            invokeChangeCallback();
        }
    }
}

void WindowsPicturePort::maybeApplyLayer1PhysicalBlanking(uint64_t virtualFramesDelivered,
                                                          bool& blankAttempted) {
    if (!topology_) return;
    topology_->setVirtualFramesDelivered(virtualFramesDelivered);
    if (blankAttempted || !activeStart_.blankPhysicalMonitors ||
        physicalRestoreOverride_.load(std::memory_order_acquire)) {
        return;
    }
    if (!canBlankPhysicalMonitors(activeStart_.blankPhysicalMonitors, blankPhysicalSupported_,
                                  usingVirtualDisplay_, !activeVirtualDisplayId_.empty(),
                                  virtualFramesDelivered)) {
        return;
    }
    blankAttempted = true;
    // Offload SetDisplayConfig + disk journal + broker IPC onto the pre-spawned
    // Background control worker so ScreenPicture takes zero locks.
    ctrlBlankRequested_.store(true, std::memory_order_release);
    if (controlEvent_) SetEvent(controlEvent_.get());
}

PictureStartResult WindowsPicturePort::start(const PictureStart& what, IPictureSink& sink) {
    stop();

    if (!startDoneEvent_) {
        PictureStartResult res;
        res.started = false;
        res.stage = PictureStage::Capture;
        res.reason = PictureReason::GraphicsFailed;
        res.detail = "Failed to allocate Windows picture start event";
        res.code = static_cast<int64_t>(E_OUTOFMEMORY);
        return res;
    }

    activeStart_ = what;
    sink_ = &sink;
    startResult_ = {};
    ResetEvent(startDoneEvent_.get());
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    startControlWorker();

    pipelineThread_ = std::thread([this]() { pipelineLoop(); });
    WaitForSingleObject(startDoneEvent_.get(), INFINITE);

    const PictureStartResult res = startResult_;
    if (!res.started) {
        if (pipelineThread_.joinable()) pipelineThread_.join();
        stopControlWorker();
        running_.store(false, std::memory_order_release);
        sink_ = nullptr;
    }
    return res;
}

PictureStartResult WindowsPicturePort::reconfigure(const PictureStart& next, IPictureSink& sink) {
    const bool keepVirtual = running_.load(std::memory_order_acquire) && usingVirtualDisplay_ &&
                             vdisplay_ != nullptr &&
                             (next.displayStrategy == DisplayStrategy::Auto ||
                              isVirtualDisplayStrategy(next.displayStrategy));
    if (!keepVirtual) {
        stop();
        return start(next, sink);
    }

    if (!startDoneEvent_) {
        stop();
        return start(next, sink);
    }

    // Stop only the capture+encode loop while keeping the virtual monitor mounted.
    preserveVirtualDisplayOnStop_.store(true, std::memory_order_release);
    stopRequested_.store(true, std::memory_order_release);
    if (orderEvent_) SetEvent(orderEvent_.get());
    if (pipelineThread_.joinable()) pipelineThread_.join();
    stopControlWorker();
    preserveVirtualDisplayOnStop_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    sink_ = nullptr;

    activeStart_ = next;
    sink_ = &sink;
    startResult_ = {};
    reconfigurePreserveVdisplay_ = true;
    ResetEvent(startDoneEvent_.get());
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    startControlWorker();

    pipelineThread_ = std::thread([this]() { pipelineLoop(); });
    WaitForSingleObject(startDoneEvent_.get(), INFINITE);

    const PictureStartResult res = startResult_;
    if (!res.started) {
        if (pipelineThread_.joinable()) pipelineThread_.join();
        stopControlWorker();
        running_.store(false, std::memory_order_release);
        sink_ = nullptr;
    }
    return res;
}

void WindowsPicturePort::stop() {
    preserveVirtualDisplayOnStop_.store(false, std::memory_order_release);
    reconfigurePreserveVdisplay_ = false;
    stopRequested_.store(true, std::memory_order_release);
    if (orderEvent_) SetEvent(orderEvent_.get());
    if (pipelineThread_.joinable()) { pipelineThread_.join(); }
    stopControlWorker();
    running_.store(false, std::memory_order_release);
    sink_ = nullptr;
}

void WindowsPicturePort::orderChanged() noexcept {
    if (orderEvent_) SetEvent(orderEvent_.get());
}

bool WindowsPicturePort::sleepInterruptible(uint32_t ms) noexcept {
    if (stopRequested_.load(std::memory_order_acquire)) return false;
    if (orderEvent_) {
        WaitForSingleObject(orderEvent_.get(), ms);
    } else {
        Sleep(ms);
    }
    return !stopRequested_.load(std::memory_order_acquire);
}

void WindowsPicturePort::cleanupCaptureAndEncodeOnly() noexcept {
    if (encoder_) {
        encoder_->shutdown();
        encoder_.reset();
    }
    satdisplayRing_.reset();
    ringCaptureTex_.reset();
    usingSatdisplayRing_ = false;
    crossSharedDstMutex_.reset();
    crossSharedSrcMutex_.reset();
    crossSharedDst_.reset();
    crossSharedSrc_.reset();
    crossSharedHandle_.reset();
    crossEncodeYuv_.reset();
    crossStageRead_.reset();
    encodeContext_.reset();
    encodeDevice_.reset();
    encodeD3D11Mod_.reset();
    converter_.shutdown();
    wgc_.shutdown();
    fallbackContext_.reset();
    fallbackDevice_.reset();
    fallbackD3D11Mod_.reset();
    dxgi_.shutdown();
    usingWgc_ = false;
    usingCrossAdapter_ = false;
    usingCrossSharedHandle_ = false;
}

void WindowsPicturePort::cleanupPipeline() {
    cleanupCaptureAndEncodeOnly();
    if (preserveVirtualDisplayOnStop_.load(std::memory_order_acquire)) {
        activeHdr10_ = false;
        return;
    }
    if (topology_) {
        topology_->setVirtualFramesDelivered(0ULL);
        if (topology_->physicalMonitorsBlanked()) {
            std::string restoreErr;
            (void)topology_->restorePhysicalMonitorsEx(restoreErr,
                                                       /*keepActiveVirtualDisplays=*/false);
        }
    }
    if (usingVirtualDisplay_ && vdisplay_) { vdisplay_->stopVirtualDisplay(); }
    usingVirtualDisplay_ = false;
    activeVirtualHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
    activeVirtualDisplayId_.clear();
    activeCaptureTargetId_.clear();
    activeHdr10_ = false;
}

void WindowsPicturePort::pipelineLoop() {
    ScopedPipelineApartment apartment;
    struct PipelineTeardownGuard {
        WindowsPicturePort* port = nullptr;
        ~PipelineTeardownGuard() {
            if (port != nullptr) {
                try {
                    port->cleanupPipeline();
                } catch (const std::exception&) { port->cleanupCaptureAndEncodeOnly(); }
            }
        }
    } teardown{this};

    const bool initialized = initializePipelineOnThread(startResult_);
    ctrlVirtualDisplayId_ = activeVirtualDisplayId_;
    if (startDoneEvent_) SetEvent(startDoneEvent_.get());
    if (!initialized) return;

    ScopedMmcssGames mmcss;
    bool blankAttempted = false;

    // ── SatelliteDisplay FrameRing / DXGI / WGC -> HLSL NV12/P010 -> GPU Encoder ──
    const ScopedThreadRole hotRole(ThreadRole::ScreenPicture);
    DxgiRecoveryState recovery;
    bool hasConvertedFrame = false;
    bool fresh = false;
    uint64_t virtualFramesDelivered = 0ULL;
    std::chrono::steady_clock::time_point lastCapturedAt = std::chrono::steady_clock::now();

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // 1. Fulfil any actionable order ONLY once a converted frame is held.
        //    Calling sink_->takeOrder(false) before Frame 0 arrives would consume
        //    the opening Keyframe order without answering it and deadlock the stream.
        if (canPollWinPictureOrder(hasConvertedFrame)) {
            const std::optional<PictureOrder> order = sink_->takeOrder(fresh);
            if (order.has_value()) {
                if (order->kind == PictureOrderKind::Repair &&
                    encoder_->maxReferenceDistance() <= 1U) {
                    sink_->onCannot();
                    continue;
                }
                WinEncodeInput encIn;
                encIn.nv12Texture =
                    usingCrossAdapter_ ? crossEncodeYuv_.get() : converter_.nv12Texture();
                encIn.splitYTexture = converter_.splitYTexture();
                encIn.splitUvTexture = converter_.splitUvTexture();
                encIn.frame = order->frame;
                encIn.refFrame = order->refFrame;
                encIn.forceKeyframe = (order->kind == PictureOrderKind::Keyframe);
                encIn.isRepair = (order->kind == PictureOrderKind::Repair);
                encIn.isAgain = (order->kind == PictureOrderKind::Again);
                encIn.bitsPerSecond = order->bitsPerSecond;
                encIn.targetBytes = order->targetBytes;
                encIn.maxBytes = order->maxBytes;

                const auto t0 = std::chrono::steady_clock::now();
                const auto captureWaitUs = static_cast<uint32_t>(std::max<int64_t>(
                    0, std::chrono::duration_cast<std::chrono::microseconds>(t0 - lastCapturedAt)
                           .count()));
                const WinEncodeOutput encoded = encoder_->encode(encIn);
                const auto t1 = std::chrono::steady_clock::now();
                const auto encodeUs = static_cast<uint32_t>(std::max<int64_t>(
                    0, std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()));

                if (encoded.status == WinEncodeStatus::Ok) {
                    EncodedPicture pic;
                    pic.annexB = encoded.annexB;
                    pic.frame = order->frame;
                    pic.refFrame =
                        (order->kind == PictureOrderKind::Keyframe) ? 0U : order->refFrame;
                    pic.capturedAt = lastCapturedAt;
                    pic.captureWaitUs = captureWaitUs;
                    pic.encodeUs = encodeUs;
                    pic.hdr10 = activeHdr10_;
                    sink_->onPicture(pic);
                    fresh = false;
                    if (usingVirtualDisplay_) {
                        ++virtualFramesDelivered;
                        maybeApplyLayer1PhysicalBlanking(virtualFramesDelivered, blankAttempted);
                    }
                } else if (encoded.status == WinEncodeStatus::CannotPredict) {
                    sink_->onCannot();
                } else if (encoded.status == WinEncodeStatus::LeftOut) {
                    sink_->onLeftOut();
                } else if (encoded.status == WinEncodeStatus::Empty) {
                    EncodedPicture pic;
                    pic.frame = order->frame;
                    pic.refFrame =
                        (order->kind == PictureOrderKind::Keyframe) ? 0U : order->refFrame;
                    pic.capturedAt = lastCapturedAt;
                    pic.captureWaitUs = captureWaitUs;
                    pic.encodeUs = encodeUs;
                    pic.hdr10 = activeHdr10_;
                    sink_->onPicture(pic);
                    fresh = false;
                } else {
                    sink_->onFailed(PictureStage::Encode, encoded.errorCode);
                    break;
                }
                continue;
            }
        }

        // 2. Acquire the next desktop update on GPU.
        if (usingSatdisplayRing_ && satdisplayRing_ && ringCaptureTex_ && fallbackContext_) {
            const satdisplay::RingEnd ringEnd = satdisplayRing_->end();
            if (ringEnd != satdisplay::RingEnd::Live) {
                sink_->onFailed(PictureStage::Capture, static_cast<int64_t>(ringEnd));
                break;
            }
            const std::optional<satdisplay::FrameSlot> taken =
                satdisplayRing_->take(*fallbackContext_.get(), *ringCaptureTex_.get());
            if (taken) {
                ConvertRequest conv;
                conv.sourceTexture = ringCaptureTex_.get();
                conv.sourceWidth = satdisplayRing_->width();
                conv.sourceHeight = satdisplayRing_->height();
                conv.rotation = DisplayRotation::Identity;
                const auto cs = static_cast<DXGI_COLOR_SPACE_TYPE>(taken->colorSpace);
                if (satdisplayRing_->format() == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    conv.colorSpace = CaptureColorSpace::ScRgbLinearFp16;
                } else if (satdisplayRing_->format() == DXGI_FORMAT_R10G10B10A2_UNORM ||
                           cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                    conv.colorSpace = CaptureColorSpace::Hdr10PqBt2020;
                } else {
                    conv.colorSpace = CaptureColorSpace::SdrBgra8;
                }
                conv.sdrWhiteNits = taken->sdrWhiteNits > 0U
                                        ? static_cast<float>(taken->sdrWhiteNits)
                                        : DEFAULT_SDR_WHITE_NITS;
                conv.peakNits = taken->peakNits > 0U ? static_cast<float>(taken->peakNits)
                                                     : DEFAULT_HDR_PEAK_NITS;
                if (!converter_.convert(conv)) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                if (usingCrossAdapter_ && !copyYuvAcrossAdapters()) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                hasConvertedFrame = true;
                fresh = true;
                lastCapturedAt = std::chrono::steady_clock::now();
            } else {
                const HANDLE waits[2] = {satdisplayRing_->frameEvent(), orderEvent_.get()};
                const DWORD waitCount = orderEvent_ ? 2U : 1U;
                WaitForMultipleObjects(waitCount, waits, FALSE, 16U);
            }
            continue;
        }

        if (usingWgc_) {
            const WgcAcquiredFrame acq = wgc_.acquire();
            if (acq.fatal) {
                sink_->onFailed(PictureStage::Capture, acq.errorCode);
                break;
            }
            if (acq.hasFrame && acq.gpuTexture != nullptr) {
                ConvertRequest conv;
                conv.sourceTexture = acq.gpuTexture;
                conv.sourceWidth = acq.width;
                conv.sourceHeight = acq.height;
                conv.rotation = DisplayRotation::Identity;
                conv.colorSpace = CaptureColorSpace::SdrBgra8;
                if (!converter_.convert(conv)) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                if (usingCrossAdapter_ && !copyYuvAcrossAdapters()) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                hasConvertedFrame = true;
                fresh = true;
                lastCapturedAt = acq.capturedAt;
            } else {
                // WGC FrameArrived signals orderEvent_ immediately on new frames;
                // bounded wait handles stop/order wakeups with zero polling delay.
                if (!sleepInterruptible(16U)) break;
            }
            continue;
        }

        const DxgiAcquiredFrame acq = dxgi_.acquire(4U);
        const DxgiRecoveryDecision dec = recovery.onEvent(acq.event);
        if (dec.blockedChanged) { sink_->onBlocked(dec.blocked); }
        if (dec.supportChanged) { requestChangeCallbackAsync(); }

        if (acq.event == DxgiEvent::FrameAcquired) {
            ICursorSink* const curSink =
                activeStart_.cursorChannel ? cursorSink_.load(std::memory_order_acquire) : nullptr;
            if (curSink != nullptr) {
                CursorUpdate cu;
                cu.seq = ++cursorSeq_;
                cu.displayKey = activeDisplayKey_;
                cu.x = static_cast<uint16_t>(std::clamp<int32_t>(acq.cursor.x, 0, 65535));
                cu.y = static_cast<uint16_t>(std::clamp<int32_t>(acq.cursor.y, 0, 65535));
                cu.width = static_cast<uint16_t>(std::min<uint32_t>(acq.cursorShapeWidth, 65535U));
                cu.height =
                    static_cast<uint16_t>(std::min<uint32_t>(acq.cursorShapeHeight, 65535U));
                cu.visible = acq.cursor.visible;
                cu.shapeChanged = acq.cursorShapeChanged;
                if (acq.cursorShapeChanged && acq.cursorShapeKind == CursorShapeKind::Color) {
                    cu.rgbaShape = acq.cursorShapeBytes;
                }
                curSink->onCursor(cu);
                // P1-6 / P2-4: cursor-only DXGI updates when separate cursor channel is active
                // never trigger redundant GPU color conversion or video re-encoding.
                if (!acq.freshPicture && hasConvertedFrame) continue;
            }
            if (acq.cursorShapeChanged) {
                if (!converter_.updateCursorShape(acq.cursorShapeKind, acq.cursorShapeWidth,
                                                  acq.cursorShapeHeight, acq.cursorShapePitch,
                                                  acq.cursorShapeBytes)) {
                    // Continue rendering without updated cursor bitmap if upload failed.
                }
            }
            if (acq.gpuTexture != nullptr) {
                ConvertRequest conv;
                conv.sourceTexture = acq.gpuTexture;
                conv.sourceWidth = acq.width;
                conv.sourceHeight = acq.height;
                conv.rotation = acq.rotation;
                conv.colorSpace = acq.colorSpace;
                conv.sdrWhiteNits = acq.sdrWhiteNits;
                conv.peakNits = acq.peakNits;
                conv.cursor = acq.cursor;
                if (curSink != nullptr) conv.cursor.visible = false;
                if (!converter_.convert(conv)) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                if (usingCrossAdapter_ && !copyYuvAcrossAdapters()) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                hasConvertedFrame = true;
                fresh = true;
                lastCapturedAt = acq.capturedAt;
            }
            continue;
        }

        if (acq.event == DxgiEvent::TimeoutNoUpdate) {
            // Re-enter loop immediately without an extra 4 ms polling sleep so pending
            // orders (Again/Keyframe/Repair) and the next DWM present run without delay.
            if (stopRequested_.load(std::memory_order_acquire)) break;
            continue;
        }

        DxgiActionKind pendingAction = dec.action;
        uint32_t pendingBackoffMs = dec.backoffMs;

        if (pendingAction == DxgiActionKind::ReacquireDuplication) {
            if (pendingBackoffMs > 0U && !sleepInterruptible(pendingBackoffMs)) break;
            std::string err;
            int64_t code = 0;
            if (!dxgi_.reacquireDuplication(err, code)) {
                if (code == static_cast<int64_t>(DXGI_ERROR_DEVICE_REMOVED) ||
                    code == static_cast<int64_t>(DXGI_ERROR_DEVICE_RESET)) {
                    const DxgiRecoveryDecision remDec = recovery.onEvent(DxgiEvent::DeviceRemoved);
                    if (remDec.action == DxgiActionKind::FailCapture) {
                        sink_->onFailed(PictureStage::Capture, code);
                        break;
                    }
                    if (remDec.action == DxgiActionKind::RecreateDevice) {
                        pendingAction = DxgiActionKind::RecreateDevice;
                        pendingBackoffMs = remDec.backoffMs;
                    }
                }
            }
            if (pendingAction == DxgiActionKind::ReacquireDuplication) continue;
        }

        if (pendingAction == DxgiActionKind::RecreateDevice) {
            const ScopedThreadRole coldRole(ThreadRole::Background);
            if (pendingBackoffMs > 0U && !sleepInterruptible(pendingBackoffMs)) break;
            std::string err;
            int64_t code = 0;
            if (encoder_) {
                encoder_->shutdown();
                encoder_.reset();
            }
            crossSharedDstMutex_.reset();
            crossSharedSrcMutex_.reset();
            crossSharedDst_.reset();
            crossSharedSrc_.reset();
            crossSharedHandle_.reset();
            usingCrossSharedHandle_ = false;
            crossEncodeYuv_.reset();
            crossStageRead_.reset();
            encodeContext_.reset();
            encodeDevice_.reset();
            encodeD3D11Mod_.reset();
            usingCrossAdapter_ = false;
            converter_.shutdown();
            if (!dxgi_.recreateDevice(err, code) ||
                !converter_.initialize(dxgi_.device(), dxgi_.context(), activeStart_.video.width,
                                       activeStart_.video.height, err, code, activeHdr10_)) {
                sink_->onFailed(PictureStage::Capture, code);
                break;
            }
            const ProbeOutcome refreshed = probeSystem(activeCaptureTargetId_);
            activeChoice_ = refreshed.choice;
            if (!setupEncoderForChoice(dxgi_.display(), refreshed.choice, refreshed.probes,
                                       activeStart_, activeHdr10_, err, code)) {
                sink_->onFailed(PictureStage::Encode, code);
                break;
            }
            hasConvertedFrame = false;
            fresh = false;
            continue;
        }

        if (pendingAction == DxgiActionKind::SwitchToWgc) {
            std::string err;
            int64_t code = 0;
            const auto& disp = dxgi_.display();
            wgc_.setFrameArrivedEvent(orderEvent_.get());
            if (disp.monitor == nullptr || dxgi_.device() == nullptr ||
                !wgc_.initialize(dxgi_.device(), dxgi_.context(), disp.monitor, disp.width,
                                 disp.height, err, code)) {
                sink_->onFailed(PictureStage::Capture, acq.errorCode);
                break;
            }
            usingWgc_ = true;
            continue;
        }

        if (pendingAction == DxgiActionKind::FailCapture) {
            sink_->onFailed(PictureStage::Capture, acq.errorCode);
            break;
        }
    }
}

} // namespace satellite::screen::win

#endif
