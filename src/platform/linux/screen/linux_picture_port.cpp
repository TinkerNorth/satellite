// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_picture_port.h"

#include "platform/linux/screen/nvenc_linux_encoder.h"
#include "platform/linux/screen/openh264_linux_encoder.h"
#include "platform/linux/screen/vaapi_encoder.h"
#include "platform/linux/screen/vulkan_video_encoder.h"

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>

namespace satellite::screen::linuxos {

namespace {

std::string envStr(const char* name) {
    const char* const raw = std::getenv(name);
    return raw != nullptr ? std::string(raw) : std::string();
}

LinuxEncoderInventory probeEncoders(std::string_view captureRenderNode) {
    LinuxEncoderInventory inv;

    const NvencProbeInfo nv = probeNvencLinux();
    inv.nvencAvailable = nv.available;
    inv.nvencGpuName = nv.gpuName;
    inv.nvencH264 = nv.supportsH264;
    inv.nvencHevc = nv.supportsHevc;
    inv.nvencMaxWidth = nv.maxWidth;
    inv.nvencMaxHeight = nv.maxHeight;

    inv.vaapiNodes = probeVaapiNodes(captureRenderNode);
    // VaapiEncoder currently packs and submits H.264 slices only; never
    // advertise HEVC on VA-API nodes until VA-API HEVC slice packing is live.
    for (LinuxRenderNodeProbe& node : inv.vaapiNodes) { node.vaapiHasHevcEncode = false; }

    const VulkanVideoProbeInfo vk = probeVulkanVideoLinux();
    // Probe Vulkan Video capabilities cleanly, but keep runtime encoder selection
    // aligned with encoders whose command submission is live (NVENC / VA-API / OpenH264).
    inv.vulkanVideoAvailable = false;
    inv.vulkanGpuName = vk.gpuName;
    inv.vulkanH264 = vk.supportsH264;
    inv.vulkanHevc = vk.supportsHevc;
    inv.vulkanMaxWidth = vk.maxWidth;
    inv.vulkanMaxHeight = vk.maxHeight;

    inv.openH264Available = probeOpenH264Linux();
    return inv;
}

} // namespace

LinuxPicturePort::LinuxPicturePort(LoadTokenFn loadToken, SaveTokenFn saveToken)
    : loadToken_(std::move(loadToken)), saveToken_(std::move(saveToken)),
      portalCapture_(loadToken_, saveToken_) {}

void LinuxPicturePort::setChangeCallback(std::function<void()> changed) {
    const std::lock_guard<std::mutex> lock(cbMtx_);
    changed_ = std::move(changed);
}

LinuxPictureDecision LinuxPicturePort::probeInternal() const {
    LinuxSessionProbe session;
    session.sessionType = envStr("XDG_SESSION_TYPE");
    session.hasWaylandDisplay = !envStr("WAYLAND_DISPLAY").empty();
    session.hasX11Display = !envStr("DISPLAY").empty();
    session.hasRestoreToken = loadToken_ && !loadToken_().empty();
    session.interactiveAllowed = false;

    std::string captureRenderNode = detectConnectedDrmRenderNode();
    const bool likelyWayland = session.sessionType == "wayland" ||
                               (session.sessionType != "x11" && session.hasWaylandDisplay);

    if (likelyWayland) {
        const PortalProbeResult pr = portalCapture_.probe();
        session.portalAvailable = pr.portalAvailable;
        session.pipeWireAvailable = pr.pipeWireAvailable;
        session.hasDisplayOutput = true;
        session.displayWidth = pr.cachedWidth;
        session.displayHeight = pr.cachedHeight;
        session.displayRefreshHz = pr.cachedRefreshHz;
    } else if (session.hasX11Display || session.sessionType == "x11") {
        const CaptureProbeInfo x11 = x11Capture_.probe();
        session.x11Available = x11.available;
        session.hasDisplayOutput = x11.hasDisplay;
        session.displayWidth = x11.width;
        session.displayHeight = x11.height;
        session.displayRefreshHz = x11.refreshHz;
        if (!x11.drmRenderNode.empty()) captureRenderNode = x11.drmRenderNode;
    }

    const LinuxEncoderInventory encoders = probeEncoders(captureRenderNode);
    return evaluateLinuxPictureSupport(session, encoders);
}

PictureSupport LinuxPicturePort::support() { return probeInternal().support; }

PictureSupport LinuxPicturePort::requestConsent() {
    const LinuxPictureDecision before = probeInternal();
    if (before.capture.canPromptInteractive) {
        const PortalConsentResult consent = portalCapture_.requestInteractiveConsent();
        if (consent.granted) {
            std::function<void()> cb;
            {
                const std::lock_guard<std::mutex> lock(cbMtx_);
                cb = changed_;
            }
            if (cb) cb();
        }
    }
    return probeInternal().support;
}

std::unique_ptr<ILinuxVideoEncoder>
LinuxPicturePort::createEncoderCascade(const LinuxEncoderInventory& inv, const PictureStart& what,
                                       uint32_t srcW, uint32_t srcH, PictureStartResult& outRes) {
    // Cascade: NVENC -> VA-API -> Vulkan Video -> OpenH264.
    const auto tryEnc =
        [&](std::unique_ptr<ILinuxVideoEncoder> enc) -> std::unique_ptr<ILinuxVideoEncoder> {
        const PictureStartResult r = enc->start(what, srcW, srcH);
        if (r.started) {
            outRes = r;
            return enc;
        }
        outRes = r;
        return nullptr;
    };

    if (inv.nvencAvailable) {
        if (auto enc = tryEnc(std::make_unique<NvencLinuxEncoder>())) return enc;
    }
    const LinuxEncoderDecision vaChoice = selectLinuxEncoder(inv);
    if (vaChoice.kind == LinuxEncoderKind::Vaapi && !vaChoice.selectedDevicePath.empty()) {
        if (auto enc = tryEnc(std::make_unique<VaapiEncoder>(vaChoice.selectedDevicePath))) {
            return enc;
        }
    }
    for (const LinuxRenderNodeProbe& node : inv.vaapiNodes) {
        if (node.devicePath == vaChoice.selectedDevicePath) continue;
        if (!node.vaapiHasH264Encode && !node.vaapiHasHevcEncode) continue;
        if (auto enc = tryEnc(std::make_unique<VaapiEncoder>(node.devicePath))) return enc;
    }
    if (inv.vulkanVideoAvailable) {
        if (auto enc = tryEnc(std::make_unique<VulkanVideoEncoder>())) return enc;
    }
    if (inv.openH264Available) {
        if (auto enc = tryEnc(std::make_unique<OpenH264LinuxEncoder>())) return enc;
    }
    return nullptr;
}

PictureStartResult LinuxPicturePort::start(const PictureStart& what, IPictureSink& sink) {
    stop();
    PictureStartResult res;
    const LinuxPictureDecision dec = probeInternal();
    if (dec.support.reason != PictureReason::None) {
        res.started = false;
        res.stage = dec.encoder.reason != PictureReason::None ? PictureStage::Encode
                                                              : PictureStage::Capture;
        res.reason = dec.support.reason;
        res.detail = dec.support.detail;
        return res;
    }

    const std::string captureNode = detectConnectedDrmRenderNode();
    const LinuxEncoderInventory inv = probeEncoders(captureNode);
    activeEncoder_ =
        createEncoderCascade(inv, what, dec.support.screen.width, dec.support.screen.height, res);
    if (!activeEncoder_) {
        res.started = false;
        res.stage = PictureStage::Encode;
        return res;
    }

    stopping_.store(false, std::memory_order_release);
    blocked_.store(false, std::memory_order_release);
    captureFailed_.store(false, std::memory_order_release);
    captureErrorCode_.store(0, std::memory_order_relaxed);
    {
        const std::lock_guard<std::mutex> lock(frameMtx_);
        hasFrame_ = false;
        freshFrame_ = false;
        latestFrame_ = {};
    }

    CaptureCallbacks cbs;
    cbs.onFrame = [this](const CapturedFrame& frame) {
        std::shared_ptr<void> replacedHold;
        {
            const std::lock_guard<std::mutex> lock(frameMtx_);
            replacedHold = std::move(latestFrame_.bufferHold);
            releaseLatestDmaBufLocked();
            latestFrame_ = frame;
            if (frame.isDmaBuf) {
                for (uint32_t i = 0; i < frame.numPlanes && i < 4U; i++) {
                    latestFrame_.dmaBufFd[i] = frame.dmaBufFd[i] >= 0
                                                   ? ::fcntl(frame.dmaBufFd[i], F_DUPFD_CLOEXEC, 0)
                                                   : -1;
                }
            } else if (frame.data != nullptr && frame.dataSize > 0) {
                latestCpuBytes_.assign(frame.data, frame.data + frame.dataSize);
                latestFrame_.data = latestCpuBytes_.data();
                latestFrame_.dataSize = latestCpuBytes_.size();
            }
            hasFrame_ = true;
            freshFrame_ = true;
        }
        replacedHold.reset();
        wake_.notify();
    };
    cbs.onBlocked = [this](bool blocked) {
        blocked_.store(blocked, std::memory_order_release);
        wake_.notify();
    };
    cbs.onFailed = [this](int64_t code) {
        captureErrorCode_.store(code, std::memory_order_relaxed);
        captureFailed_.store(true, std::memory_order_release);
        wake_.notify();
    };
    cbs.onModeChanged = [this] {
        std::function<void()> cb;
        {
            const std::lock_guard<std::mutex> lock(cbMtx_);
            cb = changed_;
        }
        if (cb) cb();
    };

    portalCapture_.setPreferDmaBuf(activeEncoder_->supportsDmaBuf());
    ILinuxCapture* const capture = dec.capture.backend == LinuxCaptureBackend::WaylandPortalPipeWire
                                       ? static_cast<ILinuxCapture*>(&portalCapture_)
                                       : static_cast<ILinuxCapture*>(&x11Capture_);

    PictureStartResult capRes = capture->start(cbs);
    if (!capRes.started) {
        activeEncoder_->stop();
        activeEncoder_.reset();
        return capRes;
    }

    activeCapture_ = capture;
    encodeThread_ = std::thread([this, &sink] { runPipeline(sink); });

    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

void LinuxPicturePort::releaseLatestDmaBufLocked() noexcept {
    if (!latestFrame_.isDmaBuf) return;
    for (int& fd : latestFrame_.dmaBufFd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

void LinuxPicturePort::runPipeline(IPictureSink& sink) {
    using Clock = std::chrono::steady_clock;
    std::vector<uint8_t> localCpuCopy;
    CapturedFrame localFrame{};
    bool lastBlocked = false;

    const auto closeLocalDmaBuf = [&localFrame] {
        localFrame.bufferHold.reset();
        if (!localFrame.isDmaBuf) return;
        for (int& fd : localFrame.dmaBufFd) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };

    while (!stopping_.load(std::memory_order_acquire)) {
        if (captureFailed_.load(std::memory_order_acquire)) {
            closeLocalDmaBuf();
            sink.onFailed(PictureStage::Capture, captureErrorCode_.load(std::memory_order_relaxed));
            return;
        }

        const bool blocked = blocked_.load(std::memory_order_acquire);
        if (blocked != lastBlocked) {
            lastBlocked = blocked;
            sink.onBlocked(blocked);
        }

        bool havePicture = false;
        bool fresh = false;
        {
            const std::lock_guard<std::mutex> lock(frameMtx_);
            havePicture = hasFrame_;
            fresh = freshFrame_;
        }

        if (blocked || !havePicture) {
            wake_.wait(std::nullopt);
            continue;
        }

        const std::optional<PictureOrder> order = sink.takeOrder(fresh);
        if (!order) {
            wake_.wait(std::nullopt);
            continue;
        }
        if (order->kind == PictureOrderKind::Repair) {
            sink.onCannot();
            continue;
        }

        closeLocalDmaBuf();
        {
            const std::lock_guard<std::mutex> lock(frameMtx_);
            localFrame = latestFrame_;
            if (localFrame.isDmaBuf) {
                for (uint32_t i = 0; i < localFrame.numPlanes && i < 4U; i++) {
                    localFrame.dmaBufFd[i] =
                        latestFrame_.dmaBufFd[i] >= 0
                            ? ::fcntl(latestFrame_.dmaBufFd[i], F_DUPFD_CLOEXEC, 0)
                            : -1;
                }
            } else if (!latestCpuBytes_.empty()) {
                localCpuCopy = latestCpuBytes_;
                localFrame.data = localCpuCopy.data();
                localFrame.dataSize = localCpuCopy.size();
            }
            freshFrame_ = false;
        }

        const Clock::time_point t0 = Clock::now();
        const LinuxEncodeRequest encReq{
            localFrame,
            *order,
            order->kind == PictureOrderKind::Keyframe,
            order->kind == PictureOrderKind::Again,
        };
        const LinuxEncodeResult encRes = activeEncoder_->encode(encReq);
        // Release the PipeWire DMA-BUF buffer as soon as GPU import/encode completes.
        closeLocalDmaBuf();
        const auto encodeUs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());

        switch (encRes.status) {
        case LinuxEncodeStatus::Ok: {
            EncodedPicture pic;
            pic.annexB = encRes.annexB;
            pic.frame = order->frame;
            pic.refFrame = order->kind == PictureOrderKind::Keyframe ? 0U : order->refFrame;
            pic.capturedAt = localFrame.capturedAt;
            pic.encodeUs = encodeUs;
            sink.onPicture(pic);
            break;
        }
        case LinuxEncodeStatus::LeftOut:
            sink.onLeftOut();
            break;
        case LinuxEncodeStatus::Cannot:
            sink.onCannot();
            break;
        case LinuxEncodeStatus::Failed:
            sink.onFailed(PictureStage::Encode, encRes.code);
            return;
        }
    }
    closeLocalDmaBuf();
}

void LinuxPicturePort::stop() {
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    if (encodeThread_.joinable()) encodeThread_.join();
    std::shared_ptr<void> held;
    {
        const std::lock_guard<std::mutex> lock(frameMtx_);
        held = std::move(latestFrame_.bufferHold);
        releaseLatestDmaBufLocked();
        hasFrame_ = false;
        freshFrame_ = false;
    }
    held.reset();
    if (activeCapture_ != nullptr) {
        activeCapture_->stop();
        activeCapture_ = nullptr;
    }
    if (activeEncoder_) {
        activeEncoder_->stop();
        activeEncoder_.reset();
    }
}

} // namespace satellite::screen::linuxos
