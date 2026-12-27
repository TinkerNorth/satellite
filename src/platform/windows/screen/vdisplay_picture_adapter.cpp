// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/vdisplay_picture_adapter.h"

#include "SatelliteVDisplayIoctl.h"

#include <algorithm>
#include <chrono>

namespace satellite::screen::win {

namespace {

using SteadyClock = std::chrono::steady_clock;

uint64_t qpcNowTicks() noexcept {
    LARGE_INTEGER li{};
    if (QueryPerformanceCounter(&li) == 0 || li.QuadPart < 0) return 0ULL;
    return static_cast<uint64_t>(li.QuadPart);
}

uint64_t qpcFrequency() noexcept {
    LARGE_INTEGER li{};
    if (QueryPerformanceFrequency(&li) == 0 || li.QuadPart <= 0) return 10'000'000ULL;
    return static_cast<uint64_t>(li.QuadPart);
}

SteadyClock::time_point capturedAtFromQpc(uint64_t captureQpc, uint64_t freq) noexcept {
    const SteadyClock::time_point now = SteadyClock::now();
    if (captureQpc == 0ULL || freq == 0ULL) return now;
    const uint64_t nowTicks = qpcNowTicks();
    if (nowTicks <= captureQpc) return now;
    const uint64_t ageUs = std::min<uint64_t>(qpcDeltaToUs(nowTicks, captureQpc, freq), 500'000ULL);
    return now - std::chrono::microseconds(static_cast<int64_t>(ageUs));
}

} // namespace

bool VDisplayPictureAdapter::prepare(const MappedVDisplayIpc& ipc, const PictureStart& startSpec,
                                     size_t maxAuBytes) {
    if (!ipc.valid()) return false;
    ipc_ = ipc;
    startSpec_ = startSpec;
    ladder_.reset(startSpec.displayStrategy);
    nextOrderId_ = 1U;
    lastCursorShapeGen_ = 0U;
    framesDelivered_.store(0ULL, std::memory_order_release);

    const size_t scratchCap = std::max<size_t>(maxAuBytes, size_t{64} * 1024U);
    auScratch_.resize(scratchCap, 0U);
    cursorShapeScratch_.resize(VDISPLAY_CURSOR_MAX_SHAPE_BYTES, 0U);
    return true;
}

void VDisplayPictureAdapter::drainCursorLockedFree(
    const OnCursorUpdateFn& onCursorUpdate) noexcept {
    if (!onCursorUpdate || ipc_.cursorSection == nullptr) return;
    VDisplayCursorSnapshot meta{};
    if (!readCursorSection(
            std::span<const uint8_t>(ipc_.cursorSection, VDISPLAY_CURSOR_SECTION_BYTES), meta,
            cursorShapeScratch_)) {
        return;
    }
    VDisplayCursorUpdate upd{};
    upd.meta = meta;
    if (meta.shapeGen != lastCursorShapeGen_ && meta.shapeBytes <= cursorShapeScratch_.size()) {
        upd.shapeBytes = std::span<const uint8_t>(cursorShapeScratch_.data(), meta.shapeBytes);
        lastCursorShapeGen_ = meta.shapeGen;
    }
    onCursorUpdate(upd);
}

VDisplayLoopOutcome VDisplayPictureAdapter::runLoop(WindowsVirtualDisplayPort& broker,
                                                    IPictureSink& sink, HANDLE orderEvent,
                                                    const std::atomic<bool>& stopRequested,
                                                    const OnFrameDeliveredFn& onFrameDelivered,
                                                    const OnCursorUpdateFn& onCursorUpdate,
                                                    int64_t* outErrorCode,
                                                    const ControlDispatch& controlDispatch) {
    if (!ipc_.valid() || auScratch_.empty()) {
        if (outErrorCode != nullptr) *outErrorCode = static_cast<int64_t>(E_UNEXPECTED);
        return VDisplayLoopOutcome::Failed;
    }

    const uint64_t freq = qpcFrequency();
    bool orderInFlight = false;
    uint32_t inFlightOrderId = 0U;
    SteadyClock::time_point orderSentAt = SteadyClock::now();
    SteadyClock::time_point lastHeartbeatSent = SteadyClock::now();
    uint32_t consecutiveEmpty = 0U;
    bool blockedState = false;
    bool notifiedFirstFrame = false;
    uint64_t lastConsumedSurfaceSeq = 0ULL;

    const auto dispatchReset = [&](uint32_t resetKind) {
        if (controlDispatch.resetPipeline) {
            controlDispatch.resetPipeline(resetKind);
            return;
        }
        std::string err;
        (void)broker.resetDriverPipeline(resetKind, err);
    };

    const auto dispatchRecommit = [&]() {
        if (controlDispatch.recommitMode) {
            controlDispatch.recommitMode();
            return;
        }
        (void)SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
        VirtualDisplayStartSpec recom{};
        recom.strategy = startSpec_.displayStrategy;
        recom.mode.width = startSpec_.video.width;
        recom.mode.height = startSpec_.video.height;
        recom.mode.virtualRefreshHz = std::max(startSpec_.video.virtualRefreshHz, 60U);
        recom.mode.hdr10 = startSpec_.video.hdr10;
        recom.clientIdentitySlot = startSpec_.clientIdentitySlot;
        recom.cursorSeparate = startSpec_.cursorChannel;
        std::string err;
        (void)broker.updateVirtualDisplayMode(recom, err);
    };

    const auto applyRecoveryStep = [&](const VDisplayRecoveryStep& step) -> VDisplayLoopOutcome {
        switch (step.action) {
        case VDisplayRecoveryAction::None:
            return VDisplayLoopOutcome::Stopped;
        case VDisplayRecoveryAction::ResetEncoderInPlace:
            dispatchReset(
                static_cast<uint32_t>(satellite::vdisplay::VDisplayResetKind::ResetEncoderInPlace));
            orderInFlight = false;
            return VDisplayLoopOutcome::Stopped;
        case VDisplayRecoveryAction::RecycleSwapChainPool:
            dispatchReset(static_cast<uint32_t>(
                satellite::vdisplay::VDisplayResetKind::RecycleSwapChainPool));
            orderInFlight = false;
            return VDisplayLoopOutcome::Stopped;
        case VDisplayRecoveryAction::ConsoleWakeRecommitMode:
            dispatchRecommit();
            orderInFlight = false;
            return VDisplayLoopOutcome::Stopped;
        case VDisplayRecoveryAction::DowngradeToVirtualCapture:
            dispatchReset(
                static_cast<uint32_t>(satellite::vdisplay::VDisplayResetKind::SwitchToCaptureOnly));
            return VDisplayLoopOutcome::DowngradeToVirtualCapture;
        case VDisplayRecoveryAction::RecycleSoftwareDevice:
            dispatchReset(static_cast<uint32_t>(
                satellite::vdisplay::VDisplayResetKind::RecycleSwapChainPool));
            dispatchRecommit();
            orderInFlight = false;
            return VDisplayLoopOutcome::Stopped;
        case VDisplayRecoveryAction::FallbackToPhysicalMirror:
            return VDisplayLoopOutcome::FallbackToPhysicalMirror;
        case VDisplayRecoveryAction::FailStream:
            if (outErrorCode != nullptr) *outErrorCode = static_cast<int64_t>(ERROR_TIMEOUT);
            return VDisplayLoopOutcome::Failed;
        }
        return VDisplayLoopOutcome::Failed;
    };

    while (!stopRequested.load(std::memory_order_acquire)) {
        const auto now = SteadyClock::now();

        // 1. Periodic 1-second heartbeat in lock-free control block (zero allocation).
        if (now - lastHeartbeatSent >= std::chrono::seconds(1)) {
            lastHeartbeatSent = now;
            VDisplayOrderSnapshot hb{};
            (void)readOrderMailbox(ipc_.control->order, hb);
            hb.hostHeartbeatUs = qpcDeltaToUs(qpcNowTicks(), 0ULL, freq);
            writeOrderMailbox(ipc_.control->order, hb);
        }

        // 2. Submit next PictureOrder into lock-free VDisplayOrderMailbox when idle.
        // Only treat the desktop as fresh when the driver has published a new DWM surface
        // (or before the first frame) so a static desktop idles without spinning at 100% FPS.
        if (!orderInFlight) {
            const uint64_t currentSurfaceSeq =
                ipc_.control->surfaceSeq.load(std::memory_order_acquire);
            const bool surfaceFresh =
                !notifiedFirstFrame || (currentSurfaceSeq != lastConsumedSurfaceSeq);
            const std::optional<PictureOrder> order = sink.takeOrder(surfaceFresh);
            if (order.has_value()) {
                lastConsumedSurfaceSeq = currentSurfaceSeq;
                VDisplayOrderSnapshot snap{};
                snap.orderId = nextOrderId_++;
                if (snap.orderId == 0U) snap.orderId = nextOrderId_++;
                snap.kind = static_cast<uint8_t>(order->kind);
                snap.codec = (startSpec_.video.codec == VideoCodec::Hevc) ? 1U : 0U;
                snap.hdr10 = startSpec_.video.hdr10 ? 1U : 0U;
                snap.cursorSeparate = startSpec_.cursorChannel ? 1U : 0U;
                snap.frame = order->frame;
                snap.refFrame = order->refFrame;
                snap.targetBytes = order->targetBytes;
                snap.maxBytes = order->maxBytes;
                snap.bitsPerSecond = order->bitsPerSecond;
                snap.encodeWidth = startSpec_.video.width;
                snap.encodeHeight = startSpec_.video.height;
                snap.encodeFps = std::max(startSpec_.video.fps, 1U);
                snap.hostHeartbeatUs = qpcDeltaToUs(qpcNowTicks(), 0ULL, freq);

                writeOrderMailbox(ipc_.control->order, snap);
                SetEvent(ipc_.orderEvent);
                orderInFlight = true;
                inFlightOrderId = snap.orderId;
                orderSentAt = now;
            }
        }

        // 3. Drain any completed access units from the lock-free SPSC VDisplayAuRing.
        VDisplayAuSlotHeader slotHdr{};
        size_t payloadBytes = 0U;
        bool poppedAny = false;
        while (popAuRing(std::span<uint8_t>(ipc_.auRing, ipc_.auRingBytes), slotHdr, auScratch_,
                         payloadBytes)) {
            poppedAny = true;
            if (slotHdr.orderId == inFlightOrderId) { orderInFlight = false; }

            if ((slotHdr.flags & VDISPLAY_AU_FLAG_BLOCKED) != 0U) {
                if (!blockedState) {
                    blockedState = true;
                    sink.onBlocked(true);
                }
                continue;
            }
            if (blockedState) {
                blockedState = false;
                sink.onBlocked(false);
            }

            if ((slotHdr.flags & VDISPLAY_AU_FLAG_LEFT_OUT) != 0U) {
                sink.onLeftOut();
                continue;
            }
            if ((slotHdr.flags & VDISPLAY_AU_FLAG_CANNOT_PREDICT) != 0U) {
                sink.onCannot();
                continue;
            }
            if ((slotHdr.flags & VDISPLAY_AU_FLAG_FAILED) != 0U) {
                if (outErrorCode != nullptr) *outErrorCode = slotHdr.errorCode;
                const VDisplayRecoveryStep step = ladder_.onDriverEncoderWedge();
                const VDisplayLoopOutcome outcome = applyRecoveryStep(step);
                if (outcome != VDisplayLoopOutcome::Stopped) return outcome;
                continue;
            }

            if (payloadBytes == 0U) {
                ++consecutiveEmpty;
                EncodedPicture emptyPic{};
                emptyPic.frame = slotHdr.frame;
                emptyPic.refFrame =
                    (slotHdr.flags & VDISPLAY_AU_FLAG_KEYFRAME) != 0U ? 0U : slotHdr.refFrame;
                emptyPic.capturedAt = capturedAtFromQpc(slotHdr.captureQpc, freq);
                emptyPic.captureWaitUs = slotHdr.captureWaitUs;
                emptyPic.encodeUs = slotHdr.encodeUs;
                emptyPic.hdr10 = (slotHdr.flags & VDISPLAY_AU_FLAG_HDR10) != 0U;
                sink.onPicture(emptyPic);
                continue;
            }

            consecutiveEmpty = 0U;
            ladder_.onFrameDelivered();

            EncodedPicture pic{};
            pic.annexB = std::span<const uint8_t>(auScratch_.data(), payloadBytes);
            pic.frame = slotHdr.frame;
            pic.refFrame =
                (slotHdr.flags & VDISPLAY_AU_FLAG_KEYFRAME) != 0U ? 0U : slotHdr.refFrame;
            pic.capturedAt = capturedAtFromQpc(slotHdr.captureQpc, freq);
            pic.captureWaitUs = slotHdr.captureWaitUs;
            pic.encodeUs = slotHdr.encodeUs;
            pic.hdr10 = (slotHdr.flags & VDISPLAY_AU_FLAG_HDR10) != 0U;
            sink.onPicture(pic);

            const uint64_t total =
                framesDelivered_.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
            if (!notifiedFirstFrame && onFrameDelivered) {
                notifiedFirstFrame = true;
                onFrameDelivered(total);
            }
        }

        if (poppedAny) continue;

        // 4. Inspect driver status seqlock for departure / stall / bypass hold ceiling.
        VDisplayStatusSnapshot drvStatus{};
        if (readDriverStatus(ipc_.control->status, drvStatus)) {
            if (drvStatus.state == VDISPLAY_STATE_FAILED) {
                if (outErrorCode != nullptr) *outErrorCode = drvStatus.lastErrorCode;
                const VDisplayRecoveryStep step = ladder_.onHostDeviceDeparture();
                const VDisplayLoopOutcome outcome = applyRecoveryStep(step);
                if (outcome != VDisplayLoopOutcome::Stopped) return outcome;
            }
            if (drvStatus.bypassActive != 0U &&
                ladder_.onBypassHoldMeasured(drvStatus.lastEncodeUs)) {
                dispatchReset(static_cast<uint32_t>(
                    satellite::vdisplay::VDisplayResetKind::DisableZeroCopyBypass));
            }
        }

        // 5. Evaluate owed stall duration through the 6-level VDisplayRecoveryLadder.
        if (orderInFlight) {
            const auto owedMs = static_cast<uint32_t>(std::max<int64_t>(
                0,
                std::chrono::duration_cast<std::chrono::milliseconds>(now - orderSentAt).count()));
            const VDisplayRecoveryStep step = ladder_.onStallProgress(owedMs, consecutiveEmpty);
            if (step.action != VDisplayRecoveryAction::None) {
                const VDisplayLoopOutcome outcome = applyRecoveryStep(step);
                if (outcome != VDisplayLoopOutcome::Stopped) return outcome;
            }
        }

        // 6. Event-driven wait on AU ready, cursor ready, or new order wake.
        HANDLE waits[3] = {ipc_.auReadyEvent, nullptr, nullptr};
        DWORD count = 1U;
        if (orderEvent != nullptr) waits[count++] = orderEvent;
        if (ipc_.cursorEvent != nullptr) waits[count++] = ipc_.cursorEvent;

        const DWORD waitRes = WaitForMultipleObjects(count, waits, FALSE, 25U);
        if (ipc_.cursorEvent != nullptr && waitRes == WAIT_OBJECT_0 + (count - 1U)) {
            drainCursorLockedFree(onCursorUpdate);
        }
    }

    return VDisplayLoopOutcome::Stopped;
}

} // namespace satellite::screen::win

#endif
