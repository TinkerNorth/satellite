// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_encode_pipeline.h"

#include "core/tracked_mutex.h"
#include "platform/windows/screen/amf_encoder.h"
#include "platform/windows/screen/mft_encoder.h"
#include "platform/windows/screen/nvenc_encoder.h"
#include "platform/windows/screen/vpl_encoder.h"
#include "platform/windows/screen/win_bitstream.h"

#include <chrono>

namespace satellite::screen::win {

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
    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    orderEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    frameWakeEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!stopEvent_ || !orderEvent_ || !frameWakeEvent_) {
        errorDetail = "Failed to create WinEncodePipeline events.";
        return false;
    }
    if (!hub_->registerConsumerEvent(frameWakeEvent_.get())) {
        errorDetail = "Capture hub consumer event limit reached.";
        stop();
        return false;
    }

    const DisplayCaptureHubInfo hubInfo = hub_->info();
    int64_t errCode = 0;
    if (!createD3D11DeviceForAdapterLuid(hubInfo.adapterLuidLow, hubInfo.adapterLuidHigh, d3d11Mod_,
                                         device_, context_, errorDetail, errCode)) {
        stop();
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

    uint64_t gen = 0ULL;
    if (!openSharedRing(gen, errorDetail)) {
        stop();
        return false;
    }
    openedGeneration_ = gen;

    const uint32_t outW = spec_.video.width > 0U ? spec_.video.width : 1920U;
    const uint32_t outH = spec_.video.height > 0U ? spec_.video.height : 1080U;
    if (!converter_.initialize(device_.get(), context_.get(), outW, outH, errorDetail, errCode,
                               spec_.video.hdr10)) {
        stop();
        return false;
    }

    if (!openEncoder(errorDetail, errCode)) {
        stop();
        return false;
    }

    if (!spec_.video.cursorChannel) {
        cursorShapeScratch_ = std::make_unique<CursorShapeCopy>();
    } else {
        cursorShapeScratch_.reset();
    }

    targetBps_.store(spec_.initialBps, std::memory_order_release);
    keyframeRequested_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    encodeThread_ = std::thread(&WinEncodePipeline::encodeLoop, this);
    return true;
}

void WinEncodePipeline::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) SetEvent(stopEvent_.get());
    if (encodeThread_.joinable()) encodeThread_.join();
    running_.store(false, std::memory_order_release);
    if (hub_ != nullptr && frameWakeEvent_) {
        hub_->unregisterConsumerEvent(frameWakeEvent_.get());
    }
    if (encoder_) {
        encoder_->shutdown();
        encoder_.reset();
    }
    converter_.shutdown();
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
    hub_ = nullptr;
    sink_ = nullptr;
}

bool WinEncodePipeline::openSharedRing(uint64_t& outGeneration, std::string& errorDetail) noexcept {
    closeSharedRing();
    if (!device1_ || hub_ == nullptr) {
        errorDetail = "ID3D11Device1 unavailable for shared capture ring.";
        return false;
    }
    WinDisplayCaptureHub::SharedRingHandles handles;
    if (!hub_->duplicateRingHandles(handles)) {
        errorDetail = "Failed to duplicate capture hub shared handles.";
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

bool WinEncodePipeline::openEncoder(std::string& errorDetail, int64_t& errorCode) {
    const DisplayCaptureHubInfo hubInfo = hub_->info();
    WinEncoderConfig cfg;
    cfg.codec = spec_.video.codec;
    cfg.width = spec_.video.width > 0U ? spec_.video.width : 1920U;
    cfg.height = spec_.video.height > 0U ? spec_.video.height : 1080U;
    cfg.fps = spec_.video.fps > 0U ? spec_.video.fps : 60U;
    cfg.bitsPerSecond = spec_.initialBps;
    cfg.maxFrameBytes = spec_.maxFrameBytes;
    cfg.hdr10 = spec_.video.hdr10;
    cfg.enableLtr = true;
    cfg.device = device_.get();
    cfg.context = context_.get();
    cfg.nv12Texture = converter_.nv12Texture();
    cfg.splitYTexture = converter_.splitYTexture();
    cfg.splitUvTexture = converter_.splitUvTexture();
    cfg.adapterLuidLow = hubInfo.adapterLuidLow;
    cfg.adapterLuidHigh = hubInfo.adapterLuidHigh;

    if (!spec_.allowSoftwareFallback) {
        // Try vendor-direct hardware encoders in priority order: NVENC -> AMF -> oneVPL -> MFT HW.
        {
            auto enc = std::make_unique<NvencEncoder>();
            if (enc->initialize(cfg, errorDetail, errorCode)) {
                encoder_ = std::move(enc);
                return true;
            }
        }
        {
            auto enc = std::make_unique<AmfEncoder>();
            if (enc->initialize(cfg, errorDetail, errorCode)) {
                encoder_ = std::move(enc);
                return true;
            }
        }
        {
            auto enc = std::make_unique<VplEncoder>();
            if (enc->initialize(cfg, errorDetail, errorCode)) {
                encoder_ = std::move(enc);
                return true;
            }
        }
        {
            auto enc = std::make_unique<MftEncoder>(true);
            if (enc->initialize(cfg, errorDetail, errorCode)) {
                encoder_ = std::move(enc);
                return true;
            }
        }
    }

    auto sw = std::make_unique<MftEncoder>(false);
    if (sw->initialize(cfg, errorDetail, errorCode)) {
        encoder_ = std::move(sw);
        return true;
    }
    return false;
}

void WinEncodePipeline::encodeLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);
    uint64_t lastSeq = 0ULL;
    uint64_t lastCursorShapeGen = 0ULL;
    bool hasConvertedFrame = false;
    std::chrono::steady_clock::time_point lastCapturedAt = std::chrono::steady_clock::now();
    uint32_t lastCaptureWaitUs = 0U;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // Re-open shared ring seamlessly if capture hub reallocated (e.g. HDR10 <-> SDR switch).
        const uint64_t curGen = hub_->info().generation;
        if (curGen != openedGeneration_) {
            std::string reopenErr;
            uint64_t newGen = 0ULL;
            if (openSharedRing(newGen, reopenErr)) {
                openedGeneration_ = newGen;
                lastSeq = 0ULL;
            }
        }

        uint32_t slotIdx = 0U;
        CapturedFrameMetaCopy meta;
        bool fresh = false;
        if (hub_->acquireLatestSlot(lastSeq, slotIdx, meta)) {
            const auto tConvertStart = std::chrono::steady_clock::now();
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
            const bool converted = converter_.convert(conv);
            hub_->releaseSlot(slotIdx);
            if (converted) {
                hasConvertedFrame = true;
                fresh = true;
                lastSeq = meta.seq;
                lastCapturedAt = std::chrono::steady_clock::time_point(
                    std::chrono::nanoseconds(meta.capturedAtSteadyNs));
                lastCaptureWaitUs =
                    static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                              std::chrono::steady_clock::now() - tConvertStart)
                                              .count());
            }
        }

        // MS-SAT-2C: NEVER poll sink_->takeOrder() before Frame 0 has been converted!
        // Consuming the opening Keyframe order without answering it deadlocks PictureLink.
        if (!hasConvertedFrame) {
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

        const auto tEncStart = std::chrono::steady_clock::now();
        const WinEncodeOutput out = encoder_->encode(in);
        const uint32_t encodeUs =
            static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - tEncStart)
                                      .count());

        if (out.status == WinEncodeStatus::Ok) {
            // LIVE-SAT-6: encoders (NVENC/AMF/oneVPL/MFT) already run single-pass Annex-B
            // sanitization with VUI/HDR10 SEI; avoid redundant second parse/copy on hot path.
            EncodedPicture pic;
            pic.annexB = out.annexB;
            pic.frame = order->frame;
            pic.refFrame = forceKey ? 0U : order->refFrame;
            pic.capturedAt = lastCapturedAt;
            pic.encodeUs = encodeUs;
            pic.captureWaitUs = lastCaptureWaitUs;
            pic.hdr10 = spec_.video.hdr10;
            pic.chroma444 = spec_.video.chroma == ChromaSubsampling::Yuv444;
            sink_->onPicture(pic);
        } else if (out.status == WinEncodeStatus::LeftOut) {
            sink_->onLeftOut();
        } else if (out.status == WinEncodeStatus::CannotPredict) {
            sink_->onCannot();
        } else if (out.status == WinEncodeStatus::Empty) {
            EncodedPicture empty;
            empty.frame = order->frame;
            empty.capturedAt = lastCapturedAt;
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
