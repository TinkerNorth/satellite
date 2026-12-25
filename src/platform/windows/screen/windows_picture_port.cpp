// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/windows_picture_port.h"

#include "core/tracked_mutex.h"
#include "platform/windows/screen/amf_encoder.h"
#include "platform/windows/screen/mft_encoder.h"
#include "platform/windows/screen/nvenc_encoder.h"
#include "platform/windows/screen/vpl_encoder.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

namespace satellite::screen::win {

namespace {

using AvSetMmThreadCharacteristicsWFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
using AvRevertMmThreadCharacteristicsFn = BOOL(WINAPI*)(HANDLE);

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
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::string devErr;
    int64_t devCode = 0;
    if (!createD3D11DeviceForAdapterLuid(adapter.luidLow, adapter.luidHigh, dev, ctx, devErr,
                                         devCode)) {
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

LRESULT CALLBACK displayWatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DISPLAYCHANGE || msg == WM_DEVICECHANGE) {
        auto* cb = reinterpret_cast<std::function<void()>*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (cb != nullptr && *cb) (*cb)();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool supportsCodec(const WinEncoderProbeResult& p, VideoCodec codec) noexcept {
    if (p.status != WinProbeStatus::Ready) return false;
    for (uint8_t i = 0; i < p.codecCount; ++i) {
        if (p.codecs[i].codec == codec) return true;
    }
    return false;
}

} // namespace

WindowsPicturePort::WindowsPicturePort() {
    orderEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    watcherReadyEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
}

WindowsPicturePort::~WindowsPicturePort() {
    stop();
    stopDisplayWatcher();
}

void WindowsPicturePort::setChangeCallback(std::function<void()> changed) {
    stopDisplayWatcher();
    changeCallback_ = std::move(changed);
    if (changeCallback_) { startDisplayWatcher(); }
}

void WindowsPicturePort::startDisplayWatcher() {
    if (!watcherReadyEvent_) return;
    ResetEvent(watcherReadyEvent_.get());
    watcherThreadId_.store(0, std::memory_order_release);
    watcherThread_ = std::thread([this]() { watcherLoop(); });
    WaitForSingleObject(watcherReadyEvent_.get(), 2000);
}

void WindowsPicturePort::stopDisplayWatcher() noexcept {
    const DWORD tid = watcherThreadId_.load(std::memory_order_acquire);
    if (tid != 0U) { PostThreadMessageW(tid, WM_QUIT, 0, 0); }
    if (watcherThread_.joinable()) { watcherThread_.join(); }
    watcherThreadId_.store(0, std::memory_order_release);
}

void WindowsPicturePort::watcherLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    watcherThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

    static constexpr const wchar_t* CLASS_NAME = L"SatelliteDisplayWatchWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = &displayWatcherWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = CLASS_NAME;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, CLASS_NAME, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                wc.hInstance, nullptr);
    if (hwnd != nullptr) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&changeCallback_));
    }
    if (watcherReadyEvent_) SetEvent(watcherReadyEvent_.get());

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (hwnd != nullptr) { DestroyWindow(hwnd); }
}

WindowsPicturePort::ProbeOutcome WindowsPicturePort::probeSystem() {
    ProbeOutcome out;
    out.display = probePrimaryDisplay();

    WinEncoderChoiceInput input;
    input.displayPresent = out.display.hasDisplay;
    input.displayAdapter = out.display.displayAdapter;

    if (shadersVerified_) {
        input.shadersCompiled = true;
    } else {
        input.shadersCompiled =
            D3D11Converter::probeShaders(input.shaderError, input.shaderErrorCode);
        if (input.shadersCompiled) shadersVerified_ = true;
    }

    if (out.display.hasDisplay && input.shadersCompiled) {
        const bool ownerHasHw = probeAdapterBackends(out.display.displayAdapter, input.probes);
        if (!ownerHasHw) {
            for (const auto& adapter : out.display.allAdapters) {
                if (adapter.isDisplayOwner || adapter.isSoftwareAdapter) continue;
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
    out.maxReferenceDistance = 1;

    if (probe.display.hasDisplay) {
        out.screen.width = probe.display.width;
        out.screen.height = probe.display.height;
        out.screen.refreshHz = probe.display.refreshHz;
    }
    out.screen.encoderCount = probe.choice.encoderCount;
    out.screen.encoders = probe.choice.encoders;
    return out;
}

bool WindowsPicturePort::initCrossAdapterTransfer(uint32_t targetLuidLow, int32_t targetLuidHigh,
                                                  uint32_t width, uint32_t height,
                                                  std::string& errorDetail, int64_t& errorCode) {
    if (!createD3D11DeviceForAdapterLuid(targetLuidLow, targetLuidHigh, encodeDevice_,
                                         encodeContext_, errorDetail, errorCode)) {
        return false;
    }

    ID3D11Device* capDev = usingWgc_ ? fallbackDevice_.get() : dxgi_.device();
    if (capDev == nullptr) {
        errorDetail = "Capture D3D11 device missing for cross-adapter transfer";
        errorCode = E_UNEXPECTED;
        return false;
    }

    D3D11_TEXTURE2D_DESC stageDesc{};
    stageDesc.Width = width;
    stageDesc.Height = height;
    stageDesc.MipLevels = 1;
    stageDesc.ArraySize = 1;
    stageDesc.Format = DXGI_FORMAT_NV12;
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
    dstDesc.Format = DXGI_FORMAT_NV12;
    dstDesc.SampleDesc.Count = 1;
    dstDesc.Usage = D3D11_USAGE_DEFAULT;
    dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    hr = encodeDevice_->CreateTexture2D(&dstDesc, nullptr, crossEncodeNv12_.put());
    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "CreateTexture2D(cross-adapter NV12) failed (" + hrHex(hr) + ")";
        return false;
    }

    usingCrossAdapter_ = true;
    return true;
}

bool WindowsPicturePort::copyNv12AcrossAdapters() {
    ID3D11DeviceContext* capCtx = usingWgc_ ? fallbackContext_.get() : dxgi_.context();
    if (capCtx == nullptr || !encodeContext_ || !crossStageRead_ || !crossEncodeNv12_ ||
        converter_.nv12Texture() == nullptr) {
        return false;
    }

    capCtx->CopyResource(crossStageRead_.get(), converter_.nv12Texture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(capCtx->Map(crossStageRead_.get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    encodeContext_->UpdateSubresource(crossEncodeNv12_.get(), 0, nullptr, mapped.pData,
                                      mapped.RowPitch, 0);
    capCtx->Unmap(crossStageRead_.get(), 0);
    return true;
}

bool WindowsPicturePort::setupEncoderForChoice(const WinEncoderChoice& choice,
                                               const std::vector<WinEncoderProbeResult>& probes,
                                               const PictureStart& what, std::string& errorDetail,
                                               int64_t& errorCode) {
    ID3D11Device* capDev = usingWgc_ ? fallbackDevice_.get() : dxgi_.device();
    ID3D11DeviceContext* capCtx = usingWgc_ ? fallbackContext_.get() : dxgi_.context();

    struct Candidate {
        WinEncoderBackend backend = WinEncoderBackend::None;
        bool crossAdapter = false;
        uint32_t luidLow = 0;
        int32_t luidHigh = 0;
    };
    std::vector<Candidate> candidates;
    candidates.push_back(
        {choice.backend, choice.crossAdapter, choice.adapterLuidLow, choice.adapterLuidHigh});

    // If the top hardware encoder fails at session-open time (e.g. consumer NVENC session cap),
    // try any other ready probe supporting the requested codec, then built-in software H.264.
    for (const auto& p : probes) {
        if (!supportsCodec(p, what.video.codec)) continue;
        if (p.backend == choice.backend && p.adapterLuidLow == choice.adapterLuidLow &&
            p.adapterLuidHigh == choice.adapterLuidHigh) {
            continue;
        }
        const bool isSw = p.backend == WinEncoderBackend::MftSoftware;
        const bool isCross = !isSw && (p.adapterLuidLow != activeChoice_.adapterLuidLow ||
                                       p.adapterLuidHigh != activeChoice_.adapterLuidHigh);
        candidates.push_back({p.backend, isCross, p.adapterLuidLow, p.adapterLuidHigh});
    }

    for (const auto& cand : candidates) {
        encodeDevice_.reset();
        encodeContext_.reset();
        crossStageRead_.reset();
        crossEncodeNv12_.reset();
        usingCrossAdapter_ = false;

        ID3D11Device* encDev = capDev;
        ID3D11DeviceContext* encCtx = capCtx;
        ID3D11Texture2D* encNv12 = converter_.nv12Texture();
        if (cand.crossAdapter && cand.backend != WinEncoderBackend::MftSoftware) {
            if (!initCrossAdapterTransfer(cand.luidLow, cand.luidHigh, what.video.width,
                                          what.video.height, errorDetail, errorCode)) {
                continue;
            }
            encDev = encodeDevice_.get();
            encCtx = encodeContext_.get();
            encNv12 = crossEncodeNv12_.get();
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
        cfg.device = encDev;
        cfg.context = encCtx;
        cfg.nv12Texture = encNv12;
        cfg.splitYTexture = converter_.splitYTexture();
        cfg.splitUvTexture = converter_.splitUvTexture();
        cfg.adapterLuidLow = cand.luidLow;
        cfg.adapterLuidHigh = cand.luidHigh;

        if (candidateEncoder->initialize(cfg, errorDetail, errorCode)) {
            encoder_ = std::move(candidateEncoder);
            return true;
        }
    }

    return false;
}

PictureStartResult WindowsPicturePort::start(const PictureStart& what, IPictureSink& sink) {
    stop();

    PictureStartResult res;
    const ProbeOutcome probe = probeSystem();
    if (probe.choice.reason != PictureReason::None) {
        res.started = false;
        res.stage = (probe.choice.reason == PictureReason::NoDisplay) ? PictureStage::Capture
                                                                      : PictureStage::Encode;
        res.reason = probe.choice.reason;
        res.detail = probe.choice.detail;
        res.code = probe.choice.code;
        return res;
    }

    activeStart_ = what;
    activeChoice_ = probe.choice;
    sink_ = &sink;
    usingWgc_ = false;
    usingCrossAdapter_ = false;

    std::string errDetail;
    int64_t errCode = 0;
    if (!dxgi_.initialize(errDetail, errCode)) {
        if (errCode == static_cast<int64_t>(DXGI_ERROR_UNSUPPORTED) &&
            probe.display.monitor != nullptr) {
            if (!createD3D11DeviceForAdapterLuid(
                    probe.display.displayAdapter.luidLow, probe.display.displayAdapter.luidHigh,
                    fallbackDevice_, fallbackContext_, errDetail, errCode) ||
                !wgc_.initialize(fallbackDevice_.get(), fallbackContext_.get(),
                                 probe.display.monitor, probe.display.width, probe.display.height,
                                 errDetail, errCode)) {
                cleanupPipeline();
                res.started = false;
                res.stage = PictureStage::Capture;
                res.reason = PictureReason::GraphicsFailed;
                res.detail = errDetail;
                res.code = errCode;
                return res;
            }
            usingWgc_ = true;
        } else {
            cleanupPipeline();
            res.started = false;
            res.stage = PictureStage::Capture;
            res.reason = (errCode == static_cast<int64_t>(DXGI_ERROR_NOT_FOUND))
                             ? PictureReason::NoDisplay
                             : PictureReason::GraphicsFailed;
            res.detail = errDetail;
            res.code = errCode;
            return res;
        }
    }

    ID3D11Device* capDev = usingWgc_ ? fallbackDevice_.get() : dxgi_.device();
    ID3D11DeviceContext* capCtx = usingWgc_ ? fallbackContext_.get() : dxgi_.context();
    if (!converter_.initialize(capDev, capCtx, what.video.width, what.video.height, errDetail,
                               errCode)) {
        cleanupPipeline();
        res.started = false;
        res.stage = PictureStage::Capture;
        res.reason = PictureReason::GraphicsFailed;
        res.detail = errDetail;
        res.code = errCode;
        return res;
    }

    if (!setupEncoderForChoice(probe.choice, probe.probes, what, errDetail, errCode)) {
        cleanupPipeline();
        res.started = false;
        res.stage = PictureStage::Encode;
        res.reason = PictureReason::GraphicsFailed;
        res.detail = errDetail;
        res.code = errCode;
        return res;
    }

    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    pipelineThread_ = std::thread([this]() { pipelineLoop(); });

    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

void WindowsPicturePort::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (orderEvent_) SetEvent(orderEvent_.get());
    if (pipelineThread_.joinable()) { pipelineThread_.join(); }
    running_.store(false, std::memory_order_release);
    cleanupPipeline();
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

void WindowsPicturePort::cleanupPipeline() noexcept {
    if (encoder_) {
        encoder_->shutdown();
        encoder_.reset();
    }
    crossEncodeNv12_.reset();
    crossStageRead_.reset();
    encodeContext_.reset();
    encodeDevice_.reset();
    converter_.shutdown();
    wgc_.shutdown();
    fallbackContext_.reset();
    fallbackDevice_.reset();
    dxgi_.shutdown();
    usingWgc_ = false;
    usingCrossAdapter_ = false;
}

void WindowsPicturePort::pipelineLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);
    ScopedMmcssGames mmcss;

    DxgiRecoveryState recovery;
    bool hasConvertedFrame = false;
    bool fresh = false;
    std::chrono::steady_clock::time_point lastCapturedAt = std::chrono::steady_clock::now();

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // 1. Fulfil any immediately actionable order (Again, Keyframe with held frame,
        //    or Next with a fresh converted picture).
        if (hasConvertedFrame || !fresh) {
            const std::optional<PictureOrder> order = sink_->takeOrder(fresh && hasConvertedFrame);
            if (order.has_value()) {
                if (order->kind == PictureOrderKind::Repair) {
                    sink_->onCannot();
                    continue;
                }
                if (hasConvertedFrame) {
                    WinEncodeInput encIn;
                    encIn.nv12Texture =
                        usingCrossAdapter_ ? crossEncodeNv12_.get() : converter_.nv12Texture();
                    encIn.splitYTexture = converter_.splitYTexture();
                    encIn.splitUvTexture = converter_.splitUvTexture();
                    encIn.forceKeyframe = (order->kind == PictureOrderKind::Keyframe);
                    encIn.isAgain = (order->kind == PictureOrderKind::Again);
                    encIn.bitsPerSecond = order->bitsPerSecond;
                    encIn.targetBytes = order->targetBytes;
                    encIn.maxBytes = order->maxBytes;

                    const auto t0 = std::chrono::steady_clock::now();
                    const WinEncodeOutput encoded = encoder_->encode(encIn);
                    const auto t1 = std::chrono::steady_clock::now();
                    const uint32_t encodeUs = static_cast<uint32_t>(std::max<int64_t>(
                        0, std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()));

                    if (encoded.status == WinEncodeStatus::Ok) {
                        EncodedPicture pic;
                        pic.annexB = encoded.annexB;
                        pic.frame = order->frame;
                        pic.refFrame =
                            (order->kind == PictureOrderKind::Keyframe) ? 0U : order->refFrame;
                        pic.capturedAt = lastCapturedAt;
                        pic.encodeUs = encodeUs;
                        sink_->onPicture(pic);
                        fresh = false;
                    } else if (encoded.status == WinEncodeStatus::LeftOut) {
                        sink_->onLeftOut();
                    } else if (encoded.status == WinEncodeStatus::Empty) {
                        EncodedPicture pic;
                        pic.frame = order->frame;
                        pic.refFrame =
                            (order->kind == PictureOrderKind::Keyframe) ? 0U : order->refFrame;
                        pic.capturedAt = lastCapturedAt;
                        pic.encodeUs = encodeUs;
                        sink_->onPicture(pic);
                        fresh = false;
                    } else {
                        sink_->onFailed(PictureStage::Encode, encoded.errorCode);
                        break;
                    }
                    continue;
                }
            }
        }

        // 2. Acquire the next desktop update on GPU.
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
                if (usingCrossAdapter_ && !copyNv12AcrossAdapters()) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                hasConvertedFrame = true;
                fresh = true;
                lastCapturedAt = acq.capturedAt;
            } else {
                if (!sleepInterruptible(8U)) break;
            }
            continue;
        }

        const DxgiAcquiredFrame acq = dxgi_.acquire(16U);
        const DxgiRecoveryDecision dec = recovery.onEvent(acq.event);
        if (dec.blockedChanged) { sink_->onBlocked(dec.blocked); }
        if (dec.supportChanged && changeCallback_) { changeCallback_(); }

        if (acq.event == DxgiEvent::FrameAcquired) {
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
                if (!converter_.convert(conv)) {
                    sink_->onFailed(PictureStage::Capture, E_FAIL);
                    break;
                }
                if (usingCrossAdapter_ && !copyNv12AcrossAdapters()) {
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
            if (!sleepInterruptible(4U)) break;
            continue;
        }

        if (dec.action == DxgiActionKind::ReacquireDuplication) {
            if (dec.backoffMs > 0U && !sleepInterruptible(dec.backoffMs)) break;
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
                }
            }
            continue;
        }

        if (dec.action == DxgiActionKind::RecreateDevice) {
            if (dec.backoffMs > 0U && !sleepInterruptible(dec.backoffMs)) break;
            std::string err;
            int64_t code = 0;
            if (encoder_) {
                encoder_->shutdown();
                encoder_.reset();
            }
            converter_.shutdown();
            if (!dxgi_.recreateDevice(err, code) ||
                !converter_.initialize(dxgi_.device(), dxgi_.context(), activeStart_.video.width,
                                       activeStart_.video.height, err, code)) {
                sink_->onFailed(PictureStage::Capture, code);
                break;
            }
            const ProbeOutcome refreshed = probeSystem();
            if (!setupEncoderForChoice(refreshed.choice, refreshed.probes, activeStart_, err,
                                       code)) {
                sink_->onFailed(PictureStage::Encode, code);
                break;
            }
            hasConvertedFrame = false;
            fresh = false;
            continue;
        }

        if (dec.action == DxgiActionKind::SwitchToWgc) {
            std::string err;
            int64_t code = 0;
            const auto& disp = dxgi_.display();
            if (disp.monitor == nullptr || dxgi_.device() == nullptr ||
                !wgc_.initialize(dxgi_.device(), dxgi_.context(), disp.monitor, disp.width,
                                 disp.height, err, code)) {
                sink_->onFailed(PictureStage::Capture, acq.errorCode);
                break;
            }
            usingWgc_ = true;
            continue;
        }

        if (dec.action == DxgiActionKind::FailCapture) {
            sink_->onFailed(PictureStage::Capture, acq.errorCode);
            break;
        }
    }
}

} // namespace satellite::screen::win

#endif
