// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__APPLE__)
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_display_capture_hub.h"

#include <algorithm>
#include <thread>

namespace satellite::screen::macos {

bool MacDisplayCaptureHub::start(const DisplayCaptureHubStart& spec, std::string& /*errorDetail*/) {
    stop();
    sourceId_ = spec.sourceId;
    displayKey_ = displayKeyFromId(sourceId_);
    width_.store(0U, std::memory_order_release);
    height_.store(0U, std::memory_order_release);
    colorSpace_.store(static_cast<uint8_t>(CaptureColorSpace::SdrBgra8), std::memory_order_release);
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
    running_.store(true, std::memory_order_release);
    return true;
}

void MacDisplayCaptureHub::stop() noexcept {
    running_.store(false, std::memory_order_release);
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        uint32_t expected = 0U;
        while (!slotStates_[i].compare_exchange_weak(
            expected, WRITER_LOCK_BIT, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            expected = 0U;
            std::this_thread::yield();
        }
        if (buffers_[i] != nullptr) {
            CVPixelBufferRelease(buffers_[i]);
            buffers_[i] = nullptr;
        }
        slots_[i].seq.store(0ULL, std::memory_order_release);
        slots_[i].activeReaders.store(0U, std::memory_order_release);
        slotStates_[i].store(0U, std::memory_order_release);
    }
    latestSeq_.store(0ULL, std::memory_order_release);
}

DisplayCaptureHubInfo MacDisplayCaptureHub::info() const noexcept {
    DisplayCaptureHubInfo out;
    out.sourceId = sourceId_;
    out.displayKey = displayKey_;
    out.surfaceKind = CapturedSurfaceKind::MacCvPixelBuffer;
    out.generation = generation_.load(std::memory_order_acquire);
    out.width = width_.load(std::memory_order_acquire);
    out.height = height_.load(std::memory_order_acquire);
    out.colorSpace = static_cast<CaptureColorSpace>(colorSpace_.load(std::memory_order_acquire));
    return out;
}

bool MacDisplayCaptureHub::tryClaimVictimSlot(uint32_t& outIdx) noexcept {
    uint32_t order[CAPTURE_HUB_RING_SLOTS]{0U, 1U, 2U, 3U};
    std::sort(std::begin(order), std::end(order), [this](uint32_t a, uint32_t b) {
        return slots_[a].seq.load(std::memory_order_acquire) <
               slots_[b].seq.load(std::memory_order_acquire);
    });
    for (const uint32_t idx : order) {
        uint32_t expected = 0U;
        if (slotStates_[idx].compare_exchange_strong(
                expected, WRITER_LOCK_BIT, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            outIdx = idx;
            return true;
        }
    }
    return false;
}

void MacDisplayCaptureHub::publishPixelBuffer(CVPixelBufferRef pixelBuffer,
                                              CaptureColorSpace colorSpace,
                                              uint64_t capturedAtSteadyNs) noexcept {
    if (!running_.load(std::memory_order_acquire) || pixelBuffer == nullptr) return;
    uint32_t idx = 0U;
    if (!tryClaimVictimSlot(idx)) return;

    CapturedFrameSlotMeta& meta = slots_[idx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);

    CVPixelBufferRetain(pixelBuffer);
    if (buffers_[idx] != nullptr) CVPixelBufferRelease(buffers_[idx]);
    buffers_[idx] = pixelBuffer;

    CapturedFrameMetaCopy payload;
    payload.capturedAtSteadyNs = capturedAtSteadyNs;
    payload.width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixelBuffer));
    payload.height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixelBuffer));
    payload.nativeFormat = static_cast<uint32_t>(CVPixelBufferGetPixelFormatType(pixelBuffer));
    payload.colorSpace = colorSpace;
    std::atomic_thread_fence(std::memory_order_release);
    meta.storePayload(payload);
    std::atomic_thread_fence(std::memory_order_release);
    meta.seq.store(nextEven, std::memory_order_release);
    slotStates_[idx].store(0U, std::memory_order_release);

    width_.store(payload.width, std::memory_order_release);
    height_.store(payload.height, std::memory_order_release);
    colorSpace_.store(static_cast<uint8_t>(colorSpace), std::memory_order_release);
    latestSlot_.store(idx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

bool MacDisplayCaptureHub::acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                                             CapturedFrameMetaCopy& outMeta,
                                             CVPixelBufferRef& outBuffer) noexcept {
    outBuffer = nullptr;
    const uint64_t latest = latestSeq_.load(std::memory_order_acquire);
    if (latest == 0ULL || latest <= minSeq) return false;
    const uint32_t idx = latestSlot_.load(std::memory_order_acquire) % CAPTURE_HUB_RING_SLOTS;

    uint32_t cur = slotStates_[idx].load(std::memory_order_acquire);
    for (;;) {
        if ((cur & WRITER_LOCK_BIT) != 0U) return false;
        if (slotStates_[idx].compare_exchange_weak(cur, cur + 1U, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
            break;
        }
    }

    CapturedFrameSlotMeta& slot = slots_[idx];
    const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1ULL) == 0ULL && s1 != 0ULL && s1 > minSeq && buffers_[idx] != nullptr) {
        slot.loadPayload(outMeta);
        outBuffer = CVPixelBufferRetain(buffers_[idx]);
        outMeta.seq = s1;
        outSlotIndex = idx;
        return true;
    }
    slotStates_[idx].fetch_sub(1U, std::memory_order_release);
    return false;
}

void MacDisplayCaptureHub::releaseSlot(uint32_t slotIndex) noexcept {
    if (slotIndex < CAPTURE_HUB_RING_SLOTS) {
        slotStates_[slotIndex].fetch_sub(1U, std::memory_order_release);
    }
}

} // namespace satellite::screen::macos

#endif
