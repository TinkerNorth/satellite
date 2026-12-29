// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_picture_port.h"

#include "core/screen/display_strategy_policy.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/tracked_mutex.h"
#include "core/sys/hot_thread_priority.h"
#include "platform/linux/screen/nvenc_linux_encoder.h"
#include "platform/linux/screen/openh264_linux_encoder.h"
#include "platform/linux/screen/vaapi_encoder.h"
#include "platform/linux/screen/vulkan_video_encoder.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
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
    inv.nvencHdr10 = nv.supportsHevcMain10;
    inv.nvencMaxWidth = nv.maxWidth;
    inv.nvencMaxHeight = nv.maxHeight;

    inv.vaapiNodes = probeVaapiNodes(captureRenderNode);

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

LinuxPicturePort::LinuxPicturePort(LoadTokenFn loadToken, SaveTokenFn saveToken,
                                   std::shared_ptr<LinuxVirtualDisplayPort> vdisplay,
                                   std::shared_ptr<LinuxDisplayTopologyPort> topology)
    : loadToken_(std::move(loadToken)), saveToken_(std::move(saveToken)),
      vdisplay_(vdisplay ? std::move(vdisplay) : std::make_shared<LinuxVirtualDisplayPort>()),
      topology_(topology ? std::move(topology)
                         : std::make_shared<LinuxDisplayTopologyPort>(vdisplay_)),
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
    LinuxPictureDecision out = evaluateLinuxPictureSupport(session, encoders);

    if (vdisplay_) {
        const LinuxVirtualDisplayDecision vdDec = vdisplay_->probeDecision(1U);
        out.support.virtualDisplayDriver = vdisplay_->probeDriver();
        if (vdDec.available && !vdDec.hdr10Supported) {
            // Compositors like Mutter/Sway virtual outputs are currently 8-bit SDR.
            out.support.hdr10Supported = out.support.hdr10Supported && vdDec.hdr10Supported;
            out.support.screen.hdr10 = out.support.hdr10Supported;
        }
        // Only override NotPermitted -> Ready when a genuinely capturable direct node
        // or compositor virtual output is live (never for an unattached headless fallback).
        const bool hasDirectCapturePath =
            vdDec.available && (vdDec.backend == LinuxVDisplayBackend::KWinScreenCast ||
                                vdDec.backend == LinuxVDisplayBackend::MutterScreenCast ||
                                vdDec.backend == LinuxVDisplayBackend::HyprlandHeadless ||
                                vdDec.backend == LinuxVDisplayBackend::SwayHeadless ||
                                (vdDec.backend == LinuxVDisplayBackend::GamescopeHeadless &&
                                 vdDec.captureExistingGamescope));
        if (hasDirectCapturePath && out.encoder.reason == PictureReason::None &&
            (out.support.reason == PictureReason::NotPermitted ||
             out.support.reason == PictureReason::NoDisplay)) {
            out.support.reason = PictureReason::None;
            out.support.detail = out.encoder.detail;
            if (out.support.screen.width == 0U) out.support.screen.width = 1920U;
            if (out.support.screen.height == 0U) out.support.screen.height = 1080U;
            if (out.support.screen.refreshHz == 0U) {
                out.support.screen.refreshHz =
                    vdDec.maxRefreshHz > 0U ? std::min(vdDec.maxRefreshHz, 240U) : 60U;
            }
        }
    }
    if (topology_) {
        out.support.displays = topology_->listDisplays();
        out.support.blankPhysicalSupported = topology_->supportsBlankingPhysical();
        out.support.physicalMonitorsBlanked = topology_->physicalMonitorsBlanked();
    }
    return out;
}

PictureSupport LinuxPicturePort::support() { return probeInternal().support; }

bool LinuxPicturePort::restorePhysicalDisplays() {
    if (!topology_) return true;
    std::string err;
    return topology_->restorePhysicalMonitors(err);
}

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
    activeHdr10_ = activeEncoder_->isHdr10Active() && what.video.hdr10 &&
                   (what.video.codec == VideoCodec::Hevc || what.video.codec == VideoCodec::Av1) &&
                   what.hdrMode != HdrMode::Sdr;
    activeStart_ = what;
    usingVirtualDisplay_ = false;
    blankPhysicalRequested_ = what.blankPhysicalMonitors;
    blankPhysicalSupported_ = topology_ && topology_->supportsBlankingPhysical();
    activeVirtualDisplayId_.clear();
    if (topology_) topology_->setVirtualFramesDelivered(0ULL);
    for (FrameSlot& slot : slots_) {
        slot.releaseDmaBuf();
        slot.frame = {};
    }
    writeSlot_ = 0U;
    readSlot_ = 2U;
    hasReadFrame_ = false;
    readySlot_.store(1U, std::memory_order_release);

    // Resolve and optionally start a compositor virtual output (KWin / Mutter /
    // Hyprland / Sway / Gamescope) when Auto or VirtualCapture is active.
    const LinuxVirtualDisplayDecision vdDec =
        vdisplay_ ? vdisplay_->probeDecision(what.clientIdentitySlot)
                  : LinuxVirtualDisplayDecision{};
    const bool wantVirtual = what.displayStrategy == DisplayStrategy::VirtualCapture ||
                             (what.displayStrategy == DisplayStrategy::Auto && vdDec.available);

    uint32_t directPipeWireNodeId = 0U;
    std::string targetOutputName;
    if (wantVirtual && vdisplay_) {
        uint32_t encMaxW = 0U;
        uint32_t encMaxH = 0U;
        const size_t encN =
            std::min<size_t>(dec.support.screen.encoderCount, dec.support.screen.encoders.size());
        for (size_t i = 0U; i < encN; ++i) {
            encMaxW = std::max(encMaxW, dec.support.screen.encoders[i].maxWidth);
            encMaxH = std::max(encMaxH, dec.support.screen.encoders[i].maxHeight);
        }
        VirtualDisplayModeRequest mreq;
        mreq.platform = HostPlatform::Linux;
        mreq.driverId = vdDec.driverId;
        mreq.viewerDisplayWidth = what.video.width;
        mreq.viewerDisplayHeight = what.video.height;
        mreq.viewerDisplayRefreshHz = what.video.fps;
        mreq.viewerCodecMaxWidth = std::max(what.video.width, 3840U);
        mreq.viewerCodecMaxHeight = std::max(what.video.height, 2160U);
        mreq.viewerCodecMaxFps = std::max(what.video.fps, 240U);
        mreq.hostEncoderMaxWidth =
            encMaxW >= 2U ? std::min<uint32_t>(encMaxW, 7680U) : std::max(what.video.width, 4096U);
        mreq.hostEncoderMaxHeight =
            encMaxH >= 2U ? std::min<uint32_t>(encMaxH, 4320U) : std::max(what.video.height, 2160U);
        mreq.hostEncoderMaxFps = vdDec.maxRefreshHz > 0U ? vdDec.maxRefreshHz : 60U;
        mreq.refreshMultiplier = what.refreshMultiplier;
        mreq.hdr10Requested = activeHdr10_;
        mreq.hdr10Supported = vdDec.hdr10Supported;

        VirtualDisplayStartSpec vspec;
        vspec.strategy = what.displayStrategy;
        vspec.mode = computeVirtualDisplayMode(mreq);
        vspec.clientIdentitySlot = what.clientIdentitySlot;
        vspec.clientSerial = vdisplayEdidSerial(what.clientIdentitySlot);
        vspec.cursorSeparate = what.cursorChannel;

        std::string vdErr;
        const VirtualDisplayState vdState = vdisplay_->startVirtualDisplay(vspec, vdErr);
        if (vdState.active) {
            usingVirtualDisplay_ = true;
            activeVirtualDisplayId_ = vdState.displayId;
            directPipeWireNodeId = vdisplay_->activePipeWireNodeId();
            targetOutputName = vdisplay_->activeOutputName();
            if (!vdState.hdr10) activeHdr10_ = false;
        } else if (what.displayStrategy == DisplayStrategy::VirtualCapture) {
            activeEncoder_->stop();
            activeEncoder_.reset();
            res.started = false;
            res.stage = PictureStage::Capture;
            res.reason = PictureReason::GraphicsFailed;
            res.detail = vdErr.empty() ? "Virtual display failed to start" : vdErr;
            return res;
        }
    }

    if (!usingVirtualDisplay_ && !what.physicalDisplayId.empty() && topology_) {
        if (const std::optional<std::string> resolved =
                topology_->resolveOutputName(what.physicalDisplayId)) {
            targetOutputName = *resolved;
        }
    }

    CaptureCallbacks cbs;
    cbs.onFrame = [this](const CapturedFrame& frame) {
        FrameSlot& slot = slots_[writeSlot_];
        slot.releaseDmaBuf();
        slot.frame = frame;
        if (frame.isDmaBuf) {
            for (uint32_t i = 0; i < frame.numPlanes && i < 4U; i++) {
                slot.frame.dmaBufFd[i] =
                    frame.dmaBufFd[i] >= 0 ? ::fcntl(frame.dmaBufFd[i], F_DUPFD_CLOEXEC, 0) : -1;
            }
        } else if (frame.data != nullptr && frame.dataSize > 0) {
            // Single copy into pre-allocated triple-buffer slot; encode thread reads
            // directly from this slot with zero mutex and zero second memcpy.
            slot.cpuBytes.resize(frame.dataSize);
            std::memcpy(slot.cpuBytes.data(), frame.data, frame.dataSize);
            slot.frame.data = slot.cpuBytes.data();
            slot.frame.dataSize = slot.cpuBytes.size();
            // Source CPU/SHM buffer has been copied; return it immediately so
            // multi-buffered SHM producers can recycle the slot without waiting.
            slot.frame.releaseBuffer();
        }
        const uint32_t prev = readySlot_.exchange(writeSlot_ | SLOT_FRESH_BIT | SLOT_POPULATED_BIT,
                                                  std::memory_order_acq_rel);
        writeSlot_ = prev & SLOT_INDEX_MASK;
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

    const bool encSupportsDmaBuf = activeEncoder_->supportsDmaBuf();
    const WaylandImageCopyProbe wlProbe = !envStr("WAYLAND_DISPLAY").empty()
                                              ? probeWaylandExtImageCopyCapture()
                                              : WaylandImageCopyProbe{};
    LinuxZeroCopyCapabilities zcCaps;
    zcCaps.hasExtImageCopy = wlProbe.supported;
    zcCaps.hasDmaBuf =
        wlProbe.hasDmaBuf || dec.capture.backend == LinuxCaptureBackend::WaylandPortalPipeWire;
    zcCaps.hasExplicitSyncObj = wlProbe.hasExplicitSyncObj;
    zcCaps.hasImplicitSyncFile = true;
    zcCaps.hasPipeWireDmaBuf = true;
    zcCaps.hasPipeWireMemFd = true;
    zcCaps.hasShm = wlProbe.hasShm || dec.capture.backend == LinuxCaptureBackend::X11Shm;
    zcCaps.encoderSupportsDmaBuf = encSupportsDmaBuf;
    zeroCopyLadder_.reset(zcCaps);

    PictureStartResult capRes;
    ILinuxCapture* capture = nullptr;
    portalCapture_.setPreferDmaBuf(encSupportsDmaBuf);

    // 1. Direct PipeWire node from KWin StreamVirtualOutput / Mutter RecordVirtual / Gamescope.
    if (directPipeWireNodeId == 0U && vdDec.captureExistingGamescope) {
        directPipeWireNodeId = PortalPipeWireCapture::discoverGamescopeNodeId();
    }
    if (directPipeWireNodeId > 0U) {
        capRes = portalCapture_.startWithDirectNode(directPipeWireNodeId, what.video.width,
                                                    what.video.height, cbs);
        if (capRes.started) capture = &portalCapture_;
    }

    // 2. Direct ext-image-copy-capture-v1 (Hyprland / Sway / KWin).
    if (capture == nullptr && wlProbe.supported) {
        waylandCapture_.setTargetOutputName(targetOutputName);
        waylandCapture_.setPreferDmaBuf(encSupportsDmaBuf);
        waylandCapture_.setIncludeCursor(!what.cursorChannel);
        capRes = waylandCapture_.start(cbs);
        if (capRes.started) capture = &waylandCapture_;
    }

    // 3. Portal + PipeWire or X11 MIT-SHM fallback.
    if (capture == nullptr) {
        ILinuxCapture* const fallback =
            dec.capture.backend == LinuxCaptureBackend::WaylandPortalPipeWire
                ? static_cast<ILinuxCapture*>(&portalCapture_)
                : static_cast<ILinuxCapture*>(&x11Capture_);
        capRes = fallback->start(cbs);
        if (capRes.started) capture = fallback;
    }

    if (capture == nullptr) {
        if (usingVirtualDisplay_ && vdisplay_) {
            vdisplay_->stopVirtualDisplay();
            usingVirtualDisplay_ = false;
        }
        activeEncoder_->stop();
        activeEncoder_.reset();
        return capRes;
    }

    activeCapture_ = capture;
    // Unconditionally pre-reserve CPU triple-buffer slots on cold start so even
    // DMA-BUF encoders falling back to PipeWire SHM never allocate on the callback.
    {
        const size_t reserveW = what.video.width > 0U ? size_t{what.video.width} : size_t{1920U};
        const size_t reserveH = what.video.height > 0U ? size_t{what.video.height} : size_t{1080U};
        const size_t reserveBytes = reserveW * reserveH * 4U;
        for (FrameSlot& slot : slots_) slot.cpuBytes.reserve(reserveBytes);
    }
    // Pre-spawn cold blanking worker when physical blanking is requested so
    // ScreenPicture never spawns a thread or acquires locks on frame delivery.
    blankTrigger_.store(false, std::memory_order_release);
    blankStop_.store(false, std::memory_order_release);
    if (usingVirtualDisplay_ && topology_ && blankPhysicalRequested_ && blankPhysicalSupported_ &&
        !activeVirtualDisplayId_.empty()) {
        const std::shared_ptr<LinuxDisplayTopologyPort> topo = topology_;
        const std::string vdId = activeVirtualDisplayId_;
        blankThread_ = std::thread([this, topo, vdId] {
            const ScopedThreadRole bgRole(ThreadRole::Background);
            while (!blankStop_.load(std::memory_order_acquire)) {
                if (blankTrigger_.exchange(false, std::memory_order_acq_rel)) {
                    std::string blankErr;
                    static_cast<void>(topo->blankPhysicalMonitors(vdId, blankErr));
                    return;
                }
                blankWake_.wait(std::nullopt);
            }
        });
    }
    encodeThread_ = std::thread([this, &sink] { runPipeline(sink); });

    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

PictureStartResult LinuxPicturePort::reconfigure(const PictureStart& next, IPictureSink& sink) {
    // Keep capture + virtual display mounted when only encoder/HDR/fps parameters change
    // on the same virtual display geometry (or same physical display).
    const LinuxVirtualDisplayDecision vdDec =
        vdisplay_ ? vdisplay_->probeDecision(next.clientIdentitySlot)
                  : LinuxVirtualDisplayDecision{};
    const bool nextWantsVirtual =
        next.displayStrategy == DisplayStrategy::VirtualCapture ||
        (next.displayStrategy == DisplayStrategy::Auto && vdDec.available);
    const bool strategyKept = (nextWantsVirtual == usingVirtualDisplay_);
    const bool physicalTargetUnchanged =
        usingVirtualDisplay_ || (next.physicalDisplayId == activeStart_.physicalDisplayId);
    const bool virtualGeometryUnchanged =
        !usingVirtualDisplay_ || (next.video.width == activeStart_.video.width &&
                                  next.video.height == activeStart_.video.height &&
                                  next.video.fps == activeStart_.video.fps &&
                                  next.refreshMultiplier == activeStart_.refreshMultiplier &&
                                  next.video.hdr10 == activeStart_.video.hdr10);
    if (activeCapture_ == nullptr || !activeEncoder_ || !encodeThread_.joinable() ||
        !strategyKept || !physicalTargetUnchanged || !virtualGeometryUnchanged) {
        stop();
        return start(next, sink);
    }

    const bool prevSupportsDmaBuf = activeEncoder_->supportsDmaBuf();

    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    if (encodeThread_.joinable()) encodeThread_.join();

    if (activeEncoder_) {
        activeEncoder_->stop();
        activeEncoder_.reset();
    }

    const LinuxPictureDecision dec = probeInternal();
    const std::string captureNode = detectConnectedDrmRenderNode();
    const LinuxEncoderInventory inv = probeEncoders(captureNode);
    PictureStartResult res;
    activeEncoder_ =
        createEncoderCascade(inv, next, dec.support.screen.width, dec.support.screen.height, res);
    if (!activeEncoder_) {
        stop();
        res.started = false;
        res.stage = PictureStage::Encode;
        return res;
    }

    // If the encoder changed DMA-BUF capability (e.g. hardware <-> OpenH264), rebuild capture
    // so PipeWire/Wayland negotiates matching buffer memory and slots_ never hold stale fds.
    if (activeEncoder_->supportsDmaBuf() != prevSupportsDmaBuf) {
        stop();
        return start(next, sink);
    }

    // Zero one-way HDR10 latch: explicitly verify the active encoder actually supports HDR10
    // (never claim HDR10 on an 8-bit OpenH264 fallback) and reset from the new PictureStart.
    activeHdr10_ = activeEncoder_->isHdr10Active() && next.video.hdr10 &&
                   (next.video.codec == VideoCodec::Hevc || next.video.codec == VideoCodec::Av1) &&
                   next.hdrMode != HdrMode::Sdr;
    if (usingVirtualDisplay_ && vdisplay_ && !vdisplay_->currentState().hdr10) {
        activeHdr10_ = false;
    }
    activeStart_ = next;
    stopping_.store(false, std::memory_order_release);
    encodeThread_ = std::thread([this, &sink] { runPipeline(sink); });
    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

void LinuxPicturePort::FrameSlot::releaseDmaBuf() noexcept {
    frame.releaseBuffer();
    if (!frame.isDmaBuf) return;
    for (int& fd : frame.dmaBufFd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

void LinuxPicturePort::runPipeline(IPictureSink& sink) {
    const ScopedThreadRole role(ThreadRole::ScreenPicture);
    const HotThreadPriority hotPriority(L"Games");
    using Clock = std::chrono::steady_clock;
    bool lastBlocked = false;
    uint64_t virtualFramesDelivered = 0ULL;
    bool blankAttempted = false;

    while (!stopping_.load(std::memory_order_acquire)) {
        if (captureFailed_.load(std::memory_order_acquire)) {
            slots_[readSlot_].releaseDmaBuf();
            hasReadFrame_ = false;
            sink.onFailed(PictureStage::Capture, captureErrorCode_.load(std::memory_order_relaxed));
            return;
        }

        const bool blocked = blocked_.load(std::memory_order_acquire);
        if (blocked != lastBlocked) {
            lastBlocked = blocked;
            sink.onBlocked(blocked);
        }

        const uint32_t readyState = readySlot_.load(std::memory_order_acquire);
        const bool fresh = (readyState & SLOT_FRESH_BIT) != 0U;
        const bool havePicture = hasReadFrame_ || ((readyState & SLOT_POPULATED_BIT) != 0U);

        if (blocked || !havePicture) {
            wake_.wait(std::nullopt);
            continue;
        }

        const std::optional<PictureOrder> order = sink.takeOrder(fresh);
        if (!order) {
            wake_.wait(std::nullopt);
            continue;
        }
        if (order->kind == PictureOrderKind::Repair &&
            activeEncoder_->maxReferenceDistance() <= 1U) {
            sink.onCannot();
            continue;
        }

        if ((readySlot_.load(std::memory_order_acquire) & SLOT_FRESH_BIT) != 0U) {
            const uint32_t prev = readySlot_.exchange(readSlot_, std::memory_order_acq_rel);
            readSlot_ = prev & SLOT_INDEX_MASK;
            hasReadFrame_ = true;
        }

        FrameSlot& current = slots_[readSlot_];
        const bool wasDmaBuf = current.frame.isDmaBuf;
        const Clock::time_point t0 = Clock::now();
        const auto captureWaitUs = static_cast<uint32_t>(std::max<int64_t>(
            0, std::chrono::duration_cast<std::chrono::microseconds>(t0 - current.frame.capturedAt)
                   .count()));
        const LinuxEncodeRequest encReq{
            current.frame,
            *order,
            order->kind == PictureOrderKind::Keyframe,
            order->kind == PictureOrderKind::Again,
        };
        const LinuxEncodeResult encRes = activeEncoder_->encode(encReq);
        // Return the PipeWire producer buffer slot immediately so capture never
        // starves, while retaining our dup'd dmaBufFd[i] until the next fresh frame
        // overwrites this slot so static-screen IDR/Repair never imports fd -1 and
        // permanently demotes to CPU SHM ([P0-S3]).
        current.frame.releaseBuffer();
        const auto encodeUs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());

        switch (encRes.status) {
        case LinuxEncodeStatus::Ok: {
            zeroCopyLadder_.recordSuccess();
            if (activeCapture_ == &waylandCapture_) waylandCapture_.notifyFrameSuccess();
            EncodedPicture pic;
            pic.annexB = encRes.annexB;
            pic.frame = order->frame;
            pic.refFrame = order->kind == PictureOrderKind::Keyframe ? 0U : order->refFrame;
            pic.capturedAt = current.frame.capturedAt;
            pic.captureWaitUs = captureWaitUs;
            pic.encodeUs = encodeUs;
            pic.hdr10 = activeHdr10_;
            sink.onPicture(pic);
            if (usingVirtualDisplay_) {
                ++virtualFramesDelivered;
                if (topology_) {
                    topology_->setVirtualFramesDelivered(virtualFramesDelivered);
                    if (!blankAttempted && blankPhysicalRequested_ &&
                        canBlankPhysicalMonitors(blankPhysicalRequested_, blankPhysicalSupported_,
                                                 true, !activeVirtualDisplayId_.empty(),
                                                 virtualFramesDelivered)) {
                        blankAttempted = true;
                        // Wake pre-spawned Background blanking worker (zero locks, zero spawn on
                        // ScreenPicture).
                        blankTrigger_.store(true, std::memory_order_release);
                        blankWake_.notify();
                    }
                }
            }
            break;
        }
        case LinuxEncodeStatus::LeftOut:
            sink.onLeftOut();
            break;
        case LinuxEncodeStatus::Cannot:
            sink.onCannot();
            break;
        case LinuxEncodeStatus::Failed:
            if (wasDmaBuf && zeroCopyLadder_.recordFailure()) {
                if (activeCapture_ == &waylandCapture_) {
                    static_cast<void>(waylandCapture_.notifyDmaBufImportFailure());
                }
                sink.onLeftOut();
                break;
            }
            sink.onFailed(PictureStage::Encode, encRes.code);
            return;
        }
    }
    // Note: keep slots_[readSlot_] intact when stopping for in-place reconfigure so a static
    // desktop can immediately answer the opening keyframe without waiting for a new capture;
    // stop() releases all three slots unconditionally after joining encodeThread_.
}

void LinuxPicturePort::stop() {
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    // 1. Stop capture production and mark buffer returners inactive while
    //    keeping returner objects alive so no new frames enter slots_.
    if (activeCapture_ != nullptr) { activeCapture_->stopProduction(); }
    // 2. Join encode thread so no consumer reads or releases slots_ concurrently.
    if (encodeThread_.joinable()) encodeThread_.join();
    // 3. Release all held DMA-BUF fds and buffer return tokens while returners
    //    are still alive (avoids dangling PwBufferReturner / SlotReturner UAF).
    hasReadFrame_ = false;
    for (FrameSlot& slot : slots_) {
        slot.releaseDmaBuf();
        slot.frame = {};
    }
    // 4. Destroy capture backend and returners only after all slots are drained.
    if (activeCapture_ != nullptr) {
        activeCapture_->stop();
        activeCapture_ = nullptr;
    }
    blankStop_.store(true, std::memory_order_release);
    blankWake_.notify();
    if (blankThread_.joinable()) blankThread_.join();
    if (activeEncoder_) {
        activeEncoder_->stop();
        activeEncoder_.reset();
    }
    if (topology_) {
        topology_->setVirtualFramesDelivered(0ULL);
        if (topology_->physicalMonitorsBlanked()) {
            std::string err;
            static_cast<void>(topology_->restorePhysicalMonitors(err));
        }
    }
    if (usingVirtualDisplay_ && vdisplay_) { vdisplay_->stopVirtualDisplay(); }
    usingVirtualDisplay_ = false;
    blankPhysicalRequested_ = false;
    activeVirtualDisplayId_.clear();
}

} // namespace satellite::screen::linuxos
