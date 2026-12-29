// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_encode_pipeline.h"

#include "core/screen/win_picture_policy.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/win_thread_env.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace satellite::screen::win {

void WinEncodePipeline::syncEmbeddedCursorRegistration(bool wantEmbedded) noexcept {
    if (hub_ == nullptr) return;
    if (wantEmbedded && !registeredEmbeddedCursor_) {
        hub_->registerEmbeddedCursorConsumer();
        registeredEmbeddedCursor_ = true;
    } else if (!wantEmbedded && registeredEmbeddedCursor_) {
        hub_->unregisterEmbeddedCursorConsumer();
        registeredEmbeddedCursor_ = false;
    }
}

bool WinEncodePipeline::isSpecDirectEligible(const EncodePipelineStart& spec) const {
    if (!hasGpuPipeline_ || hub_ == nullptr || spec.allowSoftwareFallback) return false;
    const DisplayCaptureHubInfo hubInfo = hub_->info();
    WinAdapterInfo resolved{};
    if (encoderFactory_->resolveAdapterByIndex(spec.adapterIndex, resolved)) {
        if (resolved.luidLow != hubInfo.adapterLuidLow ||
            resolved.luidHigh != hubInfo.adapterLuidHigh) {
            return false; // cross-adapter offload stays on shared-ring path
        }
    }
    return true;
}

bool WinEncodePipeline::canUseDirectFastPath() const {
    if (!isSpecDirectEligible(spec_)) return false;
    if (hub_->publishedDirectConsumer() != nullptr || hub_->activeSharedConsumerCount() != 0U) {
        return false;
    }
    return true;
}

bool WinEncodePipeline::onDirectAttach(ID3D11Device* device, ID3D11DeviceContext* context,
                                       const DisplayCaptureHubInfo&, std::string& errorDetail) {
    shutdownConverterAndEncoder();
    directHasConvertedFrame_ = false;
    directFresh_ = false;
    int64_t errCode = 0;
    if (!initConverterAndEncoder(spec_, device, context, errorDetail, errCode)) {
        shutdownConverterAndEncoder();
        return false;
    }
    return true;
}

void WinEncodePipeline::onDirectDetach() noexcept {
    shutdownConverterAndEncoder();
    directHasConvertedFrame_ = false;
    directFresh_ = false;
}

bool WinEncodePipeline::fulfillPendingDirectOrder() noexcept {
    if (!canPollWinPictureOrder(directHasConvertedFrame_) || sink_ == nullptr || !encoder_) {
        return true;
    }
    const std::optional<PictureOrder> order = sink_->takeOrder(directFresh_);
    if (!order) return true;
    if (order->kind == PictureOrderKind::Repair && encoder_->maxReferenceDistance() <= 1U) {
        sink_->onCannot();
        return true;
    }
    const bool forceKey = keyframeRequested_.exchange(false, std::memory_order_acq_rel) ||
                          order->kind == PictureOrderKind::Keyframe;
    WinEncodeInput in;
    in.nv12Texture = converter_.nv12Texture();
    in.splitYTexture = converter_.splitYTexture();
    in.splitUvTexture = converter_.splitUvTexture();
    in.frame = order->frame;
    in.refFrame = forceKey ? 0U : order->refFrame;
    in.forceKeyframe = forceKey;
    in.isRepair = order->kind == PictureOrderKind::Repair;
    in.isAgain = order->kind == PictureOrderKind::Again;
    in.bitsPerSecond = order->bitsPerSecond > 0U ? order->bitsPerSecond
                                                 : targetBps_.load(std::memory_order_acquire);
    in.targetBytes = order->targetBytes;
    in.maxBytes = order->maxBytes;

    const auto t0 = std::chrono::steady_clock::now();
    const auto captureWaitUs = static_cast<uint32_t>(std::max<int64_t>(
        0,
        std::chrono::duration_cast<std::chrono::microseconds>(t0 - directLastCapturedAt_).count()));
    const WinEncodeOutput out = encoder_->encode(in);
    const auto t1 = std::chrono::steady_clock::now();
    const auto encodeUs = static_cast<uint32_t>(std::max<int64_t>(
        0, std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()));

    if (out.status == WinEncodeStatus::Ok) {
        EncodedPicture pic;
        pic.annexB = out.annexB;
        pic.frame = order->frame;
        pic.refFrame = forceKey ? 0U : order->refFrame;
        pic.capturedAt = directLastCapturedAt_;
        pic.captureWaitUs = captureWaitUs;
        pic.encodeUs = encodeUs;
        pic.hdr10 = encoder_->isHdr10();
        pic.chroma444 = spec_.video.chroma == ChromaSubsampling::Yuv444;
        sink_->onPicture(pic);
        directFresh_ = false;
        return true;
    }
    if (out.status == WinEncodeStatus::LeftOut) {
        sink_->onLeftOut();
        return true;
    }
    if (out.status == WinEncodeStatus::CannotPredict) {
        sink_->onCannot();
        return true;
    }
    if (out.status == WinEncodeStatus::Empty) {
        EncodedPicture empty;
        empty.frame = order->frame;
        empty.refFrame = forceKey ? 0U : order->refFrame;
        empty.capturedAt = directLastCapturedAt_;
        empty.captureWaitUs = captureWaitUs;
        empty.encodeUs = encodeUs;
        empty.hdr10 = encoder_->isHdr10();
        sink_->onPicture(empty);
        directFresh_ = false;
        return true;
    }
    sink_->onFailed(PictureStage::Encode, out.errorCode);
    running_.store(false, std::memory_order_release);
    return false;
}

bool WinEncodePipeline::onDirectFrame(ID3D11Texture2D* srcTex, const CapturedFrameMetaCopy& meta,
                                      bool freshPicture, const CursorOverlay& cursor,
                                      bool cursorShapeChanged, CursorShapeKind shapeKind,
                                      uint32_t shapeW, uint32_t shapeH, uint32_t shapePitch,
                                      std::span<const uint8_t> shapeBytes) noexcept {
    if (spec_.video.cursorChannel && !freshPicture && directHasConvertedFrame_) {
        return fulfillPendingDirectOrder();
    }
    if (!spec_.video.cursorChannel && cursorShapeChanged) {
        (void)converter_.updateCursorShape(shapeKind, shapeW, shapeH, shapePitch, shapeBytes);
    }
    ConvertRequest conv;
    conv.sourceTexture = srcTex;
    conv.sourceWidth = meta.width;
    conv.sourceHeight = meta.height;
    conv.rotation = meta.rotation;
    conv.colorSpace = meta.colorSpace;
    conv.sdrWhiteNits = meta.sdrWhiteNits;
    conv.peakNits = meta.peakNits;
    conv.cursor = cursor;
    if (spec_.video.cursorChannel) conv.cursor.visible = false;
    if (!converter_.convert(conv)) {
        if (sink_ != nullptr) sink_->onFailed(PictureStage::Capture, static_cast<int64_t>(E_FAIL));
        running_.store(false, std::memory_order_release);
        return false;
    }
    directHasConvertedFrame_ = true;
    directFresh_ = true;
    directLastCapturedAt_ =
        std::chrono::steady_clock::time_point(std::chrono::nanoseconds(meta.capturedAtSteadyNs));
    return fulfillPendingDirectOrder();
}

bool WinEncodePipeline::onDirectIdleTick() noexcept { return fulfillPendingDirectOrder(); }

void WinEncodePipeline::onDirectBlocked(bool blocked) noexcept {
    if (sink_ != nullptr) sink_->onBlocked(blocked);
}

void WinEncodePipeline::onDirectFatal(int64_t code) noexcept {
    if (sink_ != nullptr) sink_->onFailed(PictureStage::Capture, code);
    running_.store(false, std::memory_order_release);
}

bool WinEncodePipeline::promoteToSharedRing() {
    if (!directMode_ || hub_ == nullptr || sink_ == nullptr) return true;
    hub_->unbindDirectSingleConsumer(this);
    directMode_ = false;
    std::string err;
    if (!startSharedRingPath(err)) {
        sink_->onFailed(PictureStage::Encode, static_cast<int64_t>(E_FAIL));
        running_.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

bool WinEncodePipeline::startSharedRingPath(std::string& errorDetail) {
    if (!hub_->registerConsumerEvent(frameWakeEvent_.get())) {
        errorDetail = "Capture hub consumer event limit reached.";
        return false;
    }

    int64_t errCode = 0;
    if (hasGpuPipeline_) {
        const DisplayCaptureHubInfo hubInfo = hub_->info();
        if (!createD3D11DeviceForAdapterLuid(hubInfo.adapterLuidLow, hubInfo.adapterLuidHigh,
                                             d3d11Mod_, device_, context_, errorDetail, errCode)) {
            return false;
        }

        ID3D11Device1* d1 = nullptr;
        if (SUCCEEDED(
                device_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&d1))) &&
            d1 != nullptr) {
            device1_.reset(d1);
        }
        ID3D11Device5* d5 = nullptr;
        if (SUCCEEDED(
                device_->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&d5))) &&
            d5 != nullptr) {
            device5_.reset(d5);
        }
        ID3D11DeviceContext4* c4 = nullptr;
        if (SUCCEEDED(context_->QueryInterface(__uuidof(ID3D11DeviceContext4),
                                               reinterpret_cast<void**>(&c4))) &&
            c4 != nullptr) {
            context4_.reset(c4);
        }
    }

    uint64_t gen = 0ULL;
    if (!openSharedRing(gen, errorDetail)) { return false; }
    openedGeneration_ = gen;

    if (!initConverterAndEncoder(spec_, device_.get(), context_.get(), errorDetail, errCode)) {
        return false;
    }

    if (!spec_.video.cursorChannel) {
        cursorShapeScratch_ = std::make_unique<CursorShapeCopy>();
        syncEmbeddedCursorRegistration(true);
    } else {
        cursorShapeScratch_.reset();
    }

    if (stopEvent_) ResetEvent(stopEvent_.get());
    targetBps_.store(spec_.initialBps, std::memory_order_release);
    keyframeRequested_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    encodeThread_ = std::thread(&WinEncodePipeline::encodeLoop, this);
    return true;
}

bool WinEncodePipeline::start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec,
                              IPictureSink& sink, std::string& errorDetail) {
    stop();
    auto* winHub = static_cast<WinDisplayCaptureHub*>(hub.nativeHubPointer());
    if (winHub == nullptr) {
        errorDetail = "Incompatible capture hub for WinEncodePipeline.";
        return false;
    }
    hub_ = winHub;
    spec_ = spec;
    sink_ = &sink;
    hasGpuPipeline_ = hub_->hasGpuDevice();
    directMode_ = false;

    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    orderEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    frameWakeEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!stopEvent_ || !orderEvent_ || !frameWakeEvent_) {
        errorDetail = "Failed to create WinEncodePipeline events.";
        stop();
        return false;
    }

    targetBps_.store(spec_.initialBps, std::memory_order_release);
    keyframeRequested_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);

    // Section 5.2 single-consumer same-device zero-copy fast path:
    // Avoids extra D3D11 device, CopyResource, ID3D11Fence, and cross-thread wake jitter!
    if (canUseDirectFastPath()) {
        std::string directErr;
        if (hub_->tryBindDirectSingleConsumer(this, orderEvent_.get(), directErr)) {
            directMode_ = true;
            running_.store(true, std::memory_order_release);
            return true;
        }
    }

    // Multi-consumer / cross-adapter / software / test path: promote any existing direct
    // consumer seamlessly onto the 4-slot SHARED_NTHANDLE ring first.
    hub_->demoteDirectConsumerForSharedRing();
    if (!startSharedRingPath(errorDetail)) {
        stop();
        return false;
    }
    return true;
}

PipelineReconfigureResult WinEncodePipeline::reconfigure(const EncodePipelineStart& next,
                                                         std::string& errorDetail) {
    if (hub_ == nullptr || sink_ == nullptr) {
        errorDetail = "Cannot reconfigure stopped WinEncodePipeline.";
        return PipelineReconfigureResult::UnsupportedOrFailed;
    }
    const EncodePipelineStart prevSpec = spec_;

    if (directMode_) {
        hub_->unbindDirectSingleConsumer(this);
        spec_ = next;
        targetBps_.store(spec_.initialBps, std::memory_order_release);
        keyframeRequested_.store(true, std::memory_order_release);
        // BLK-07: check direct eligibility for `next` (cross-adapter or software fallback
        // must transition cleanly to the shared-ring path instead of staying in directMode_).
        if (isSpecDirectEligible(next)) {
            if (hub_->tryBindDirectSingleConsumer(this, orderEvent_.get(), errorDetail)) {
                running_.store(true, std::memory_order_release);
                return PipelineReconfigureResult::Applied;
            }
        } else {
            directMode_ = false;
            if (startSharedRingPath(errorDetail)) { return PipelineReconfigureResult::Applied; }
            syncEmbeddedCursorRegistration(false);
            if (frameWakeEvent_) hub_->unregisterConsumerEvent(frameWakeEvent_.get());
            shutdownConverterAndEncoder();
            closeSharedRing();
            context4_.reset();
            device5_.reset();
            device1_.reset();
            context_.reset();
            device_.reset();
            d3d11Mod_.reset();
        }
        // RES-7 rollback back into direct mode!
        spec_ = prevSpec;
        std::string rollbackErr;
        if (hub_->tryBindDirectSingleConsumer(this, orderEvent_.get(), rollbackErr)) {
            directMode_ = true;
            targetBps_.store(spec_.initialBps, std::memory_order_release);
            keyframeRequested_.store(true, std::memory_order_release);
            running_.store(true, std::memory_order_release);
            return PipelineReconfigureResult::RolledBack;
        }
        directMode_ = false;
        running_.store(false, std::memory_order_release);
        return PipelineReconfigureResult::UnsupportedOrFailed;
    }

    // Pause ONLY the encode thread while preserving hub registration, D3D11 device,
    // and opened shared ring textures.
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) SetEvent(stopEvent_.get());
    if (encodeThread_.joinable()) encodeThread_.join();
    running_.store(false, std::memory_order_release);

    shutdownConverterAndEncoder();
    int64_t errCode = 0;
    if (!initConverterAndEncoder(next, device_.get(), context_.get(), errorDetail, errCode)) {
        // RES-7 rollback: restore previous working converter + encoder mode cleanly.
        std::string rollbackErr;
        int64_t rollbackCode = 0;
        shutdownConverterAndEncoder();
        if (initConverterAndEncoder(prevSpec, device_.get(), context_.get(), rollbackErr,
                                    rollbackCode)) {
            spec_ = prevSpec;
            if (stopEvent_) ResetEvent(stopEvent_.get());
            targetBps_.store(spec_.initialBps, std::memory_order_release);
            keyframeRequested_.store(true, std::memory_order_release);
            stopRequested_.store(false, std::memory_order_release);
            running_.store(true, std::memory_order_release);
            encodeThread_ = std::thread(&WinEncodePipeline::encodeLoop, this);
            return PipelineReconfigureResult::RolledBack;
        }
        return PipelineReconfigureResult::UnsupportedOrFailed;
    }

    spec_ = next;
    if (!spec_.video.cursorChannel) {
        if (!cursorShapeScratch_) cursorShapeScratch_ = std::make_unique<CursorShapeCopy>();
        syncEmbeddedCursorRegistration(true);
    } else {
        syncEmbeddedCursorRegistration(false);
        cursorShapeScratch_.reset();
    }

    if (stopEvent_) ResetEvent(stopEvent_.get());
    targetBps_.store(spec_.initialBps, std::memory_order_release);
    keyframeRequested_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    encodeThread_ = std::thread(&WinEncodePipeline::encodeLoop, this);
    return PipelineReconfigureResult::Applied;
}

void WinEncodePipeline::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (directMode_ && hub_ != nullptr) {
        hub_->unbindDirectSingleConsumer(this);
        directMode_ = false;
    }
    if (stopEvent_) SetEvent(stopEvent_.get());
    if (encodeThread_.joinable()) encodeThread_.join();
    running_.store(false, std::memory_order_release);
    syncEmbeddedCursorRegistration(false);
    if (hub_ != nullptr && frameWakeEvent_) {
        hub_->unregisterConsumerEvent(frameWakeEvent_.get());
    }
    shutdownConverterAndEncoder();
    cursorShapeScratch_.reset();
    closeSharedRing();
    context4_.reset();
    device5_.reset();
    device1_.reset();
    context_.reset();
    device_.reset();
    d3d11Mod_.reset();
    frameWakeEvent_.reset();
    orderEvent_.reset();
    stopEvent_.reset();
    hasGpuPipeline_ = false;
    hub_ = nullptr;
    sink_ = nullptr;
}

void WinEncodePipeline::shutdownCrossAdapter() noexcept {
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
    usingCrossAdapter_ = false;
    usingCrossSharedHandle_ = false;
}

void WinEncodePipeline::shutdownConverterAndEncoder() noexcept {
    if (encoder_) {
        encoder_->shutdown();
        encoder_.reset();
    }
    shutdownCrossAdapter();
    converter_.shutdown();
}

bool WinEncodePipeline::initConverterAndEncoder(const EncodePipelineStart& spec, ID3D11Device* dev,
                                                ID3D11DeviceContext* ctx, std::string& errorDetail,
                                                int64_t& errorCode) {
    const uint32_t outW = spec.video.width > 0U ? spec.video.width : 1920U;
    const uint32_t outH = spec.video.height > 0U ? spec.video.height : 1080U;
    bool wantHdr10 =
        spec.video.hdr10 &&
        (spec.video.codec == VideoCodec::Hevc || spec.video.codec == VideoCodec::Av1) &&
        spec.hdrMode != HdrMode::Sdr;

    if (hasGpuPipeline_) {
        if (!converter_.initialize(dev, ctx, outW, outH, errorDetail, errorCode, wantHdr10)) {
            if (wantHdr10 && spec.hdrMode == HdrMode::Auto) {
                wantHdr10 = false;
                if (!converter_.initialize(dev, ctx, outW, outH, errorDetail, errorCode, false)) {
                    return false;
                }
            } else {
                return false;
            }
        }
    }

    if (!openEncoder(spec, dev, ctx, wantHdr10, errorDetail, errorCode)) {
        // Item 11: HdrMode::Auto gracefully retries SDR NV12 when HDR10 encoder open fails.
        if (wantHdr10 && spec.hdrMode == HdrMode::Auto) {
            shutdownConverterAndEncoder();
            if (hasGpuPipeline_ &&
                !converter_.initialize(dev, ctx, outW, outH, errorDetail, errorCode, false)) {
                return false;
            }
            if (openEncoder(spec, dev, ctx, false, errorDetail, errorCode)) return true;
        }
        return false;
    }
    return true;
}

bool WinEncodePipeline::openSharedRing(uint64_t& outGeneration, std::string& errorDetail) noexcept {
    closeSharedRing();
    if (hub_ == nullptr) {
        errorDetail = "Capture hub missing for shared ring open.";
        return false;
    }
    WinDisplayCaptureHub::SharedRingHandles handles;
    if (!hub_->duplicateRingHandles(handles)) {
        errorDetail = "Failed to duplicate capture hub shared handles.";
        return false;
    }
    if (!hasGpuPipeline_) {
        outGeneration = handles.generation;
        return true;
    }
    if (!device1_) {
        errorDetail = "ID3D11Device1 unavailable for shared capture ring.";
        return false;
    }
    auto closeAll = [&]() noexcept {
        for (HANDLE& h : handles.textureHandles) {
            if (h != nullptr) {
                CloseHandle(h);
                h = nullptr;
            }
        }
        if (handles.fenceHandle != nullptr) {
            CloseHandle(handles.fenceHandle);
            handles.fenceHandle = nullptr;
        }
    };

    for (size_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        ID3D11Texture2D* rawTex = nullptr;
        const HRESULT hr =
            device1_->OpenSharedResource1(handles.textureHandles[i], __uuidof(ID3D11Texture2D),
                                          reinterpret_cast<void**>(&rawTex));
        if (FAILED(hr) || rawTex == nullptr) {
            closeAll();
            closeSharedRing();
            errorDetail = "OpenSharedResource1 failed on capture hub slot.";
            return false;
        }
        openedTextures_[i].reset(rawTex);
    }

    if (device5_ && handles.fenceHandle != nullptr) {
        ID3D11Fence* rawFence = nullptr;
        if (SUCCEEDED(device5_->OpenSharedFence(handles.fenceHandle, __uuidof(ID3D11Fence),
                                                reinterpret_cast<void**>(&rawFence))) &&
            rawFence != nullptr) {
            sharedFence_.reset(rawFence);
        }
    }

    closeAll();
    outGeneration = handles.generation;
    return true;
}

void WinEncodePipeline::closeSharedRing() noexcept {
    for (auto& tex : openedTextures_) tex.reset();
    sharedFence_.reset();
}

bool WinEncodePipeline::initCrossAdapterTransfer(uint32_t targetLuidLow, int32_t targetLuidHigh,
                                                 uint32_t width, uint32_t height, bool p010,
                                                 std::string& errorDetail, int64_t& errorCode) {
    shutdownCrossAdapter();
    if (!hasGpuPipeline_) {
        usingCrossAdapter_ = true;
        return true;
    }
    if (!createD3D11DeviceForAdapterLuid(targetLuidLow, targetLuidHigh, encodeD3D11Mod_,
                                         encodeDevice_, encodeContext_, errorDetail, errorCode)) {
        return false;
    }
    if (!device_) {
        errorDetail = "Capture D3D11 device missing for cross-adapter transfer.";
        errorCode = static_cast<int64_t>(E_UNEXPECTED);
        return false;
    }

    const DXGI_FORMAT yuvFormat = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;

    // Prefer zero-CPU GPU cross-adapter transfer via SHARED_NTHANDLE + KEYEDMUTEX
    // before falling back to CPU staging readback.
    {
        D3D11_TEXTURE2D_DESC sharedDesc{};
        sharedDesc.Width = width;
        sharedDesc.Height = height;
        sharedDesc.MipLevels = 1U;
        sharedDesc.ArraySize = 1U;
        sharedDesc.Format = yuvFormat;
        sharedDesc.SampleDesc.Count = 1U;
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

        constexpr DWORD kSharedHandleAllAccess = 0x10000000UL;
        const HRESULT createSrcHr = device_->CreateTexture2D(&sharedDesc, nullptr, sharedSrc.put());
        const HRESULT qiResHr =
            (SUCCEEDED(createSrcHr) && sharedSrc)
                ? sharedSrc->QueryInterface(__uuidof(IDXGIResource1), dxgiRes.vput())
                : E_FAIL;
        const HRESULT shareHr =
            (SUCCEEDED(qiResHr) && dxgiRes)
                ? dxgiRes->CreateSharedHandle(nullptr, kSharedHandleAllAccess, nullptr, &rawHandle)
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
            localDstDesc.MipLevels = 1U;
            localDstDesc.ArraySize = 1U;
            localDstDesc.Format = yuvFormat;
            localDstDesc.SampleDesc.Count = 1U;
            localDstDesc.Usage = D3D11_USAGE_DEFAULT;
            localDstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(encodeDevice_->CreateTexture2D(&localDstDesc, nullptr,
                                                         crossEncodeYuv_.put())) &&
                crossEncodeYuv_) {
                usingCrossSharedHandle_ = true;
                usingCrossAdapter_ = true;
                return true;
            }
            shutdownCrossAdapter();
            if (!createD3D11DeviceForAdapterLuid(targetLuidLow, targetLuidHigh, encodeD3D11Mod_,
                                                 encodeDevice_, encodeContext_, errorDetail,
                                                 errorCode)) {
                return false;
            }
        } else if (rawHandle != nullptr) {
            CloseHandle(rawHandle);
        }
    }

    D3D11_TEXTURE2D_DESC stageDesc{};
    stageDesc.Width = width;
    stageDesc.Height = height;
    stageDesc.MipLevels = 1U;
    stageDesc.ArraySize = 1U;
    stageDesc.Format = yuvFormat;
    stageDesc.SampleDesc.Count = 1U;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HRESULT hr = device_->CreateTexture2D(&stageDesc, nullptr, crossStageRead_.put());
    if (FAILED(hr)) {
        errorCode = static_cast<int64_t>(hr);
        errorDetail = "CreateTexture2D(cross-adapter staging) failed (" + hrHex(hr) + ")";
        return false;
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    dstDesc.Width = width;
    dstDesc.Height = height;
    dstDesc.MipLevels = 1U;
    dstDesc.ArraySize = 1U;
    dstDesc.Format = yuvFormat;
    dstDesc.SampleDesc.Count = 1U;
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

bool WinEncodePipeline::copyYuvAcrossAdapters() noexcept {
    if (!hasGpuPipeline_) return true;
    if (!context_ || !encodeContext_ || !crossEncodeYuv_ || converter_.nv12Texture() == nullptr) {
        return false;
    }
    if (usingCrossSharedHandle_ && crossSharedSrc_ && crossSharedDst_ && crossSharedSrcMutex_ &&
        crossSharedDstMutex_) {
        if (FAILED(crossSharedSrcMutex_->AcquireSync(0ULL, 100U))) return false;
        context_->CopyResource(crossSharedSrc_.get(), converter_.nv12Texture());
        context_->Flush();
        crossSharedSrcMutex_->ReleaseSync(1ULL);
        if (FAILED(crossSharedDstMutex_->AcquireSync(1ULL, 100U))) return false;
        encodeContext_->CopyResource(crossEncodeYuv_.get(), crossSharedDst_.get());
        crossSharedDstMutex_->ReleaseSync(0ULL);
        return true;
    }
    if (!crossStageRead_) return false;
    context_->CopyResource(crossStageRead_.get(), converter_.nv12Texture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(crossStageRead_.get(), 0U, D3D11_MAP_READ, 0U, &mapped))) return false;
    encodeContext_->UpdateSubresource(crossEncodeYuv_.get(), 0U, nullptr, mapped.pData,
                                      mapped.RowPitch, 0U);
    context_->Unmap(crossStageRead_.get(), 0U);
    return true;
}

bool WinEncodePipeline::openEncoder(const EncodePipelineStart& spec, ID3D11Device* capDev,
                                    ID3D11DeviceContext* capCtx, bool useHdr10,
                                    std::string& errorDetail, int64_t& errorCode) {
    const DisplayCaptureHubInfo hubInfo = hub_->info();
    const uint32_t outW = spec.video.width > 0U ? spec.video.width : 1920U;
    const uint32_t outH = spec.video.height > 0U ? spec.video.height : 1080U;
    const uint32_t outFps = std::max<uint32_t>(spec.video.fps, 1U);

    // Item 10: resolve spec.adapterIndex to target LUID / deviceId (cross-adapter offload).
    uint32_t targetLuidLow = hubInfo.adapterLuidLow;
    int32_t targetLuidHigh = hubInfo.adapterLuidHigh;
    uint32_t targetDeviceId = hubInfo.adapterDeviceId;
    WinAdapterInfo resolvedAdapter{};
    if (!spec.allowSoftwareFallback &&
        encoderFactory_->resolveAdapterByIndex(spec.adapterIndex, resolvedAdapter)) {
        targetLuidLow = resolvedAdapter.luidLow;
        targetLuidHigh = resolvedAdapter.luidHigh;
        targetDeviceId = resolvedAdapter.deviceId;
    }

    struct Candidate {
        WinEncoderBackend backend = WinEncoderBackend::None;
        bool crossAdapter = false;
        uint32_t luidLow = 0U;
        int32_t luidHigh = 0;
        uint32_t deviceId = 0U;
    };
    std::vector<Candidate> candidates;

    if (!spec.allowSoftwareFallback) {
        const WinSystemProbeOutcome probed =
            encoderFactory_->probeForAdapter(targetLuidLow, targetLuidHigh, hubInfo.sourceId);
        const auto addCand = [&](WinEncoderBackend backend, uint32_t lLow, int32_t lHigh) {
            if (backend == WinEncoderBackend::None) return;
            for (const auto& existing : candidates) {
                if (existing.backend == backend && existing.luidLow == lLow &&
                    existing.luidHigh == lHigh) {
                    return;
                }
            }
            const bool isSw = backend == WinEncoderBackend::MftSoftware;
            const bool isCross =
                !isSw && (lLow != hubInfo.adapterLuidLow || lHigh != hubInfo.adapterLuidHigh);
            uint32_t devId = findAdapterDeviceId(probed.display, lLow, lHigh);
            if (devId == 0U && lLow == targetLuidLow && lHigh == targetLuidHigh) {
                devId = targetDeviceId;
            }
            candidates.push_back({backend, isCross, lLow, lHigh, devId});
        };

        // 1. Prefer ready hardware encoders on the explicitly selected target adapter.
        for (const auto& p : probed.probes) {
            if (p.backend == WinEncoderBackend::MftSoftware) continue;
            if (p.adapterLuidLow == targetLuidLow && p.adapterLuidHigh == targetLuidHigh &&
                probeSupportsCodec(p, spec.video.codec, useHdr10)) {
                addCand(p.backend, p.adapterLuidLow, p.adapterLuidHigh);
            }
        }
        // 2. Then vendor-chosen top candidate.
        if (probed.choice.reason == PictureReason::None &&
            probed.choice.backend != WinEncoderBackend::MftSoftware) {
            addCand(probed.choice.backend, probed.choice.adapterLuidLow,
                    probed.choice.adapterLuidHigh);
        }
        // 3. Any other ready hardware probe supporting codec/bit-depth (e.g. session-cap fallback).
        for (const auto& p : probed.probes) {
            if (p.backend == WinEncoderBackend::MftSoftware) continue;
            if (probeSupportsCodec(p, spec.video.codec, useHdr10)) {
                addCand(p.backend, p.adapterLuidLow, p.adapterLuidHigh);
            }
        }
    }
    // 4. Final fallback: built-in MFT software encoder (SDR only; never forces HDR10).
    if (!useHdr10 || spec.allowSoftwareFallback) {
        candidates.push_back({WinEncoderBackend::MftSoftware, false, hubInfo.adapterLuidLow,
                              hubInfo.adapterLuidHigh, hubInfo.adapterDeviceId});
    }

    for (const auto& cand : candidates) {
        shutdownCrossAdapter();
        ID3D11Device* encDev = capDev;
        ID3D11DeviceContext* encCtx = capCtx;
        ID3D11Texture2D* encYuv = converter_.nv12Texture();
        if (cand.crossAdapter && cand.backend != WinEncoderBackend::MftSoftware) {
            if (capDev != device_.get()) continue; // direct mode only supports same-adapter HW
            if (!initCrossAdapterTransfer(cand.luidLow, cand.luidHigh, outW, outH, useHdr10,
                                          errorDetail, errorCode)) {
                continue;
            }
            encDev = encodeDevice_.get();
            encCtx = encodeContext_.get();
            encYuv = crossEncodeYuv_.get();
        }

        auto candidateEncoder = encoderFactory_->createEncoder(cand.backend);
        if (!candidateEncoder) continue;

        WinEncoderConfig cfg;
        cfg.codec = spec.video.codec;
        cfg.width = outW;
        cfg.height = outH;
        cfg.fps = outFps;
        cfg.bitsPerSecond = spec.initialBps;
        cfg.maxFrameBytes = spec.maxFrameBytes;
        cfg.hdr10 = useHdr10 && cand.backend != WinEncoderBackend::MftSoftware;
        cfg.hdr10Metadata = hubInfo.masteringMetadata;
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
            return true;
        }
    }
    return false;
}

void WinEncodePipeline::encodeLoop() {
    ScopedPipelineApartment apartment;
    ScopedMmcssGames mmcss;
    const ScopedThreadRole role(ThreadRole::ScreenPicture);

    uint64_t lastSeq = 0ULL;
    uint64_t lastCursorShapeGen = 0ULL;
    uint64_t lastCursorPoseGen = 0ULL;
    uint32_t consecutiveReopenFailures = 0U;
    bool hasConvertedFrame = false;
    bool lastBlocked = false;
    std::chrono::steady_clock::time_point lastCapturedAt = std::chrono::steady_clock::now();
    uint32_t lastCaptureWaitUs = 0U;

    const auto tryReopenSharedRing = [&]() noexcept -> int {
        // Returns: 1 = reopened cleanly, 0 = transient wait (retry), -1 = fatal (break loop).
        if (hasGpuPipeline_ && device_) {
            const HRESULT removedHr = device_->GetDeviceRemovedReason();
            if (FAILED(removedHr)) {
                sink_->onFailed(PictureStage::Capture, static_cast<int64_t>(removedHr));
                return -1;
            }
        }
        std::string reopenErr;
        uint64_t newGen = 0ULL;
        if (openSharedRing(newGen, reopenErr)) {
            openedGeneration_ = newGen;
            lastSeq = 0ULL;
            consecutiveReopenFailures = 0U;
            return 1;
        }
        ++consecutiveReopenFailures;
        constexpr uint32_t MAX_CONSECUTIVE_REOPEN_FAILURES = 20U;
        if (consecutiveReopenFailures >= MAX_CONSECUTIVE_REOPEN_FAILURES) {
            sink_->onFailed(PictureStage::Capture, static_cast<int64_t>(E_FAIL));
            return -1;
        }
        const HANDLE waits[2] = {stopEvent_.get(), frameWakeEvent_.get()};
        const DWORD res = WaitForMultipleObjects(2U, waits, FALSE, 5U);
        return res == WAIT_OBJECT_0 ? -1 : 0;
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // Item 6: immediate fatal capture error propagation (no 1 s PICTURE_OWED_FOR stall).
        int64_t fatalCode = 0;
        if (hub_->checkFatalError(fatalCode)) {
            sink_->onFailed(PictureStage::Capture, fatalCode);
            break;
        }

        // Item 5: propagate UAC / secure desktop blocked edge state lock-free.
        const bool nowBlocked = hub_->isBlocked();
        if (nowBlocked != lastBlocked) {
            lastBlocked = nowBlocked;
            sink_->onBlocked(nowBlocked);
        }

        // ERR-R4-02 / BLK-05: lock-free generation check + bounded TDR-safe reopen!
        const uint64_t curGen = hub_->generation();
        if (curGen != openedGeneration_) {
            const int reopenState = tryReopenSharedRing();
            if (reopenState < 0) break;
            if (reopenState == 0) continue;
        }

        // ERR-R4-06: re-composite cached frame on cursor-only updates for !cursorChannel viewers.
        const uint64_t curCursorPoseGen =
            !spec_.video.cursorChannel ? hub_->cursorPoseGeneration() : lastCursorPoseGen;
        const bool cursorOnlyRefresh = !spec_.video.cursorChannel && hasConvertedFrame &&
                                       (curCursorPoseGen != lastCursorPoseGen);

        uint32_t slotIdx = 0U;
        CapturedFrameMetaCopy meta;
        bool fresh = false;
        if (hub_->acquireLatestSlot(cursorOnlyRefresh ? 0ULL : lastSeq, slotIdx, meta)) {
            // ERR-R4-02 / BLK-05: validate seqlock ringGeneration AFTER acquireLatestSlot() to
            // eliminate TOCTOU race and never busy-spin on a post-TDR removed device!
            if (meta.ringGeneration != openedGeneration_) {
                hub_->releaseSlot(slotIdx);
                if (tryReopenSharedRing() < 0) break;
                continue;
            }

            const auto tConvertStart = std::chrono::steady_clock::now();
            bool converted = true;
            if (hasGpuPipeline_) {
                if (context4_ && sharedFence_ && meta.fenceValue > 0ULL) {
                    // GPU-side fence wait: zero CPU stall!
                    (void)context4_->Wait(sharedFence_.get(), meta.fenceValue);
                }
                ConvertRequest conv;
                conv.sourceTexture = openedTextures_[slotIdx].get();
                conv.sourceWidth = meta.width;
                conv.sourceHeight = meta.height;
                conv.rotation = meta.rotation;
                conv.colorSpace = meta.colorSpace;
                conv.sdrWhiteNits = meta.sdrWhiteNits;
                conv.peakNits = meta.peakNits;
                if (!spec_.video.cursorChannel) {
                    if (cursorShapeScratch_ &&
                        hub_->copyCursorShapeIfNewer(lastCursorShapeGen, *cursorShapeScratch_)) {
                        (void)converter_.updateCursorShape(
                            static_cast<CursorShapeKind>(cursorShapeScratch_->kind),
                            cursorShapeScratch_->width, cursorShapeScratch_->height,
                            cursorShapeScratch_->pitch, cursorShapeScratch_->span());
                    }
                    conv.cursor = hub_->latestCursorOverlay();
                }
                converted = converter_.convert(conv);
                if (converted && usingCrossAdapter_) { converted = copyYuvAcrossAdapters(); }
            }
            hub_->releaseSlot(slotIdx);
            if (converted) {
                hasConvertedFrame = true;
                fresh = true;
                lastSeq = meta.seq;
                lastCursorPoseGen = curCursorPoseGen;
                lastCapturedAt = std::chrono::steady_clock::time_point(
                    std::chrono::nanoseconds(meta.capturedAtSteadyNs));
                lastCaptureWaitUs =
                    static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                              std::chrono::steady_clock::now() - tConvertStart)
                                              .count());
            }
        }

        // Item 14 (MS-SAT-2C): NEVER poll sink_->takeOrder() before Frame 0 is converted!
        if (!canPollWinPictureOrder(hasConvertedFrame)) {
            const HANDLE waits[2] = {stopEvent_.get(), frameWakeEvent_.get()};
            const DWORD res = WaitForMultipleObjects(2U, waits, FALSE, INFINITE);
            if (res == WAIT_OBJECT_0) break;
            continue;
        }

        const std::optional<PictureOrder> order = sink_->takeOrder(fresh);
        if (!order) {
            const HANDLE waits[3] = {stopEvent_.get(), frameWakeEvent_.get(), orderEvent_.get()};
            const DWORD res = WaitForMultipleObjects(3U, waits, FALSE, INFINITE);
            if (res == WAIT_OBJECT_0) break;
            continue;
        }

        // Item 12: Repair LTR distance guard (match WindowsPicturePort behavior).
        if (order->kind == PictureOrderKind::Repair && encoder_->maxReferenceDistance() <= 1U) {
            sink_->onCannot();
            continue;
        }

        const bool forceKey = keyframeRequested_.exchange(false, std::memory_order_acq_rel) ||
                              order->kind == PictureOrderKind::Keyframe;
        WinEncodeInput in;
        in.nv12Texture = usingCrossAdapter_ ? crossEncodeYuv_.get() : converter_.nv12Texture();
        in.splitYTexture = converter_.splitYTexture();
        in.splitUvTexture = converter_.splitUvTexture();
        in.frame = order->frame;
        in.refFrame = forceKey ? 0U : order->refFrame;
        in.forceKeyframe = forceKey;
        in.isRepair = order->kind == PictureOrderKind::Repair;
        in.isAgain = order->kind == PictureOrderKind::Again;
        in.bitsPerSecond = order->bitsPerSecond > 0U ? order->bitsPerSecond
                                                     : targetBps_.load(std::memory_order_acquire);
        in.targetBytes = order->targetBytes;
        in.maxBytes = order->maxBytes;

        const auto tEncStart = std::chrono::steady_clock::now();
        const WinEncodeOutput out = encoder_->encode(in);
        const uint32_t encodeUs =
            static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - tEncStart)
                                      .count());

        if (out.status == WinEncodeStatus::Ok) {
            EncodedPicture pic;
            pic.annexB = out.annexB;
            pic.frame = order->frame;
            pic.refFrame = forceKey ? 0U : order->refFrame;
            pic.capturedAt = lastCapturedAt;
            pic.encodeUs = encodeUs;
            pic.captureWaitUs = lastCaptureWaitUs;
            // Item 11 bugfix: stamp actual encoder HDR10 state (never true on SW fallback!).
            pic.hdr10 = encoder_->isHdr10();
            pic.chroma444 = spec_.video.chroma == ChromaSubsampling::Yuv444;
            sink_->onPicture(pic);
        } else if (out.status == WinEncodeStatus::LeftOut) {
            sink_->onLeftOut();
        } else if (out.status == WinEncodeStatus::CannotPredict) {
            sink_->onCannot();
        } else if (out.status == WinEncodeStatus::Empty) {
            EncodedPicture empty;
            empty.frame = order->frame;
            empty.refFrame = forceKey ? 0U : order->refFrame;
            empty.capturedAt = lastCapturedAt;
            empty.encodeUs = encodeUs;
            empty.captureWaitUs = lastCaptureWaitUs;
            empty.hdr10 = encoder_->isHdr10();
            sink_->onPicture(empty);
        } else {
            sink_->onFailed(PictureStage::Encode, out.errorCode);
            break;
        }
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::win

#endif
