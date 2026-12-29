// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__linux__)

#include "platform/linux/screen/linux_encode_pipeline.h"

#include "core/tracked_mutex.h"
#include "platform/linux/screen/nvenc_linux_encoder.h"
#include "platform/linux/screen/openh264_linux_encoder.h"
#include "platform/linux/screen/vaapi_encoder.h"

#include <poll.h>
#include <unistd.h>

#include <chrono>

namespace satellite::screen::linuxos {

bool LinuxEncodePipeline::openEncoder(uint32_t srcW, uint32_t srcH, std::string& errorDetail) {
    PictureStart what;
    what.video = spec_.video;
    what.bitsPerSecond = spec_.initialBps;
    what.maxFrameBytes = spec_.maxFrameBytes;
    what.hdrMode = spec_.hdrMode;

    if (!spec_.allowSoftwareFallback) {
        if (probeNvencLinux().available) {
            auto enc = std::make_unique<NvencLinuxEncoder>();
            const PictureStartResult res = enc->start(what, srcW, srcH);
            if (res.started) {
                encoder_ = std::move(enc);
                return true;
            }
            errorDetail = res.detail;
        }
        const std::string renderNode = detectConnectedDrmRenderNode();
        const auto nodes = probeVaapiNodes(renderNode);
        for (const auto& node : nodes) {
            if (!node.devicePath.empty()) {
                auto enc = std::make_unique<VaapiEncoder>(node.devicePath);
                const PictureStartResult res = enc->start(what, srcW, srcH);
                if (res.started) {
                    encoder_ = std::move(enc);
                    return true;
                }
                errorDetail = res.detail;
            }
        }
    }

    if (spec_.video.codec == VideoCodec::H264 && probeOpenH264Linux()) {
        auto sw = std::make_unique<OpenH264LinuxEncoder>();
        const PictureStartResult res = sw->start(what, srcW, srcH);
        if (res.started) {
            encoder_ = std::move(sw);
            return true;
        }
        errorDetail = res.detail;
    }
    if (errorDetail.empty()) {
        errorDetail = "No compatible Linux video encoder (NVENC/VA-API/OpenH264) is available.";
    }
    return false;
}

bool LinuxEncodePipeline::start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec,
                                IPictureSink& sink, std::string& errorDetail) {
    stop();
    auto* linuxHub = static_cast<LinuxDisplayCaptureHub*>(hub.nativeHubPointer());
    if (linuxHub == nullptr) {
        errorDetail = "Incompatible capture hub for LinuxEncodePipeline.";
        return false;
    }
    hub_ = linuxHub;
    spec_ = spec;
    sink_ = &sink;

    const DisplayCaptureHubInfo hubInfo = hub_->info();
    const uint32_t srcW =
        hubInfo.width > 0U ? hubInfo.width : (spec_.video.width > 0U ? spec_.video.width : 1920U);
    const uint32_t srcH = hubInfo.height > 0U
                              ? hubInfo.height
                              : (spec_.video.height > 0U ? spec_.video.height : 1080U);
    if (!openEncoder(srcW, srcH, errorDetail)) {
        stop();
        return false;
    }

    targetBps_.store(spec.initialBps, std::memory_order_release);
    keyframeRequested_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&LinuxEncodePipeline::workerLoop, this);
    return true;
}

void LinuxEncodePipeline::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
    if (encoder_) {
        encoder_->stop();
        encoder_.reset();
    }
    hub_ = nullptr;
    sink_ = nullptr;
}

void LinuxEncodePipeline::workerLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);
    uint64_t lastSeq = 0ULL;
    uint64_t appliedBps = spec_.initialBps;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        uint32_t slotIdx = 0U;
        CapturedFrameMetaCopy meta;
        int dmabufFd = -1;
        int fenceFd = -1;
        const uint8_t* shmData = nullptr;
        size_t shmBytes = 0U;
        uint32_t stride = 0U;
        uint64_t modifier = DRM_MODIFIER_LINEAR;

        const bool fresh = hub_->acquireLatestSlot(lastSeq, slotIdx, meta, dmabufFd, fenceFd,
                                                   &shmData, &shmBytes, &stride, &modifier);
        if (!fresh) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        const auto tWaitStart = std::chrono::steady_clock::now();
        if (fenceFd >= 0) {
            pollfd pfd{};
            pfd.fd = fenceFd;
            pfd.events = POLLIN;
            (void)::poll(&pfd, 1U, 16);
            ::close(fenceFd);
            fenceFd = -1;
        }
        const uint32_t captureWaitUs =
            static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - tWaitStart)
                                      .count());

        const std::optional<PictureOrder> order = sink_->takeOrder(true);
        if (order) {
            const uint64_t wantBps = order->bitsPerSecond > 0U
                                         ? order->bitsPerSecond
                                         : targetBps_.load(std::memory_order_acquire);
            if (wantBps != appliedBps && wantBps > 0U) {
                if (encoder_->reconfigureBitrate(wantBps)) appliedBps = wantBps;
            }

            CapturedFrame frame;
            frame.width = meta.width;
            frame.height = meta.height;
            frame.drmFormat = meta.nativeFormat != 0U ? meta.nativeFormat : FOURCC_XRGB8888;
            frame.drmModifier = modifier;
            frame.sequence = meta.seq;
            frame.capturedAt = std::chrono::steady_clock::time_point(
                std::chrono::nanoseconds(meta.capturedAtSteadyNs));
            if (dmabufFd >= 0) {
                frame.isDmaBuf = true;
                frame.numPlanes = 1U;
                frame.dmaBufFd[0] = dmabufFd;
                frame.planeStride[0] = stride;
            } else {
                frame.isDmaBuf = false;
                frame.data = shmData;
                frame.dataSize = shmBytes;
                frame.stride = stride;
            }

            const bool forceKey = keyframeRequested_.exchange(false, std::memory_order_acq_rel) ||
                                  order->kind == PictureOrderKind::Keyframe;
            const auto tEncStart = std::chrono::steady_clock::now();
            const LinuxEncodeResult res = encoder_->encode(LinuxEncodeRequest{
                frame, *order, forceKey, order->kind == PictureOrderKind::Again});
            const uint32_t encodeUs =
                static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now() - tEncStart)
                                          .count());

            if (res.status == LinuxEncodeStatus::Ok) {
                EncodedPicture pic;
                pic.annexB = res.annexB;
                pic.frame = order->frame;
                pic.refFrame = forceKey ? 0U : order->refFrame;
                pic.capturedAt = frame.capturedAt;
                pic.encodeUs = encodeUs;
                pic.captureWaitUs = captureWaitUs;
                pic.hdr10 = encoder_->isHdr10Active();
                pic.chroma444 = spec_.video.chroma == ChromaSubsampling::Yuv444;
                sink_->onPicture(pic);
            } else if (res.status == LinuxEncodeStatus::LeftOut) {
                sink_->onLeftOut();
            } else if (res.status == LinuxEncodeStatus::Cannot) {
                sink_->onCannot();
            } else {
                sink_->onFailed(PictureStage::Encode, res.code);
                if (dmabufFd >= 0) ::close(dmabufFd);
                hub_->releaseSlot(slotIdx);
                break;
            }
        }

        if (dmabufFd >= 0) ::close(dmabufFd);
        lastSeq = meta.seq;
        hub_->releaseSlot(slotIdx);
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::linuxos

#endif
