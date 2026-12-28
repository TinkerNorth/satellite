// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__APPLE__)
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_display_capture_hub.h"

namespace satellite::screen::macos {

bool MacDisplayCaptureHub::start(const DisplayCaptureHubStart& spec, std::string& /*errorDetail*/) {
    stop();
    info_ = {};
    info_.sourceId = spec.sourceId;
    info_.displayKey = displayKeyFromId(spec.sourceId);
    info_.surfaceKind = CapturedSurfaceKind::MacCvPixelBuffer;
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
    running_.store(true, std::memory_order_release);
    return true;
}

void MacDisplayCaptureHub::stop() noexcept {
    running_.store(false, std::memory_order_release);
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        if (buffers_[i] != nullptr) {
            CVPixelBufferRelease(buffers_[i]);
            buffers_[i] = nullptr;
        }
        slots_[i].seq.store(0ULL, std::memory_order_release);
        slots_[i].activeReaders.store(0U, std::memory_order_release);
    }
    latestSeq_.store(0ULL, std::memory_order_release);
}

DisplayCaptureHubInfo MacDisplayCaptureHub::info() const noexcept {
    DisplayCaptureHubInfo out = info_;
    out.generation = generation_.load(std::memory_order_acquire);
    return out;
}

uint32_t MacDisplayCaptureHub::chooseVictimSlot() const noexcept {
    uint32_t bestFree = CAPTURE_HUB_RING_SLOTS;
    uint64_t bestFreeSeq = UINT64_MAX;
    uint32_t oldestAny = 0U;
    uint64_t oldestAnySeq = UINT64_MAX;
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        const uint64_t s = slots_[i].seq.load(std::memory_order_acquire);
        if (s < oldestAnySeq) {
            oldestAnySeq = s;
            oldestAny = i;
        }
        if (slots_[i].activeReaders.load(std::memory_order_acquire) == 0U && s < bestFreeSeq) {
            bestFreeSeq = s;
            bestFree = i;
        }
    }
    return bestFree < CAPTURE_HUB_RING_SLOTS ? bestFree : oldestAny;
}

void MacDisplayCaptureHub::publishPixelBuffer(CVPixelBufferRef pixelBuffer,
                                              CaptureColorSpace colorSpace,
                                              uint64_t capturedAtSteadyNs) noexcept {
    if (!running_.load(std::memory_order_acquire) || pixelBuffer == nullptr) return;
    const uint32_t idx = chooseVictimSlot();
    CapturedFrameSlotMeta& meta = slots_[idx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);

    CVPixelBufferRetain(pixelBuffer);
    if (buffers_[idx] != nullptr) CVPixelBufferRelease(buffers_[idx]);
    buffers_[idx] = pixelBuffer;

    meta.capturedAtSteadyNs = capturedAtSteadyNs;
    meta.width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixelBuffer));
    meta.height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixelBuffer));
    meta.nativeFormat = static_cast<uint32_t>(CVPixelBufferGetPixelFormatType(pixelBuffer));
    meta.colorSpace = colorSpace;
    meta.seq.store(nextEven, std::memory_order_release);

    info_.width = meta.width;
    info_.height = meta.height;
    info_.colorSpace = colorSpace;
    latestSlot_.store(idx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

bool MacDisplayCaptureHub::acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                                             CapturedFrameSlotMeta& outMeta,
                                             CVPixelBufferRef& outBuffer) noexcept {
    outBuffer = nullptr;
    const uint64_t latest = latestSeq_.load(std::memory_order_acquire);
    if (latest == 0ULL || latest <= minSeq) return false;
    const uint32_t idx = latestSlot_.load(std::memory_order_acquire) % CAPTURE_HUB_RING_SLOTS;
    CapturedFrameSlotMeta& slot = slots_[idx];
    slot.activeReaders.fetch_add(1U, std::memory_order_acq_rel);
    const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1ULL) == 0ULL && s1 != 0ULL && buffers_[idx] != nullptr) {
        outMeta.capturedAtSteadyNs = slot.capturedAtSteadyNs;
        outMeta.width = slot.width;
        outMeta.height = slot.height;
        outMeta.nativeFormat = slot.nativeFormat;
        outMeta.colorSpace = slot.colorSpace;
        outBuffer = CVPixelBufferRetain(buffers_[idx]);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) == s1) {
            outMeta.seq.store(s1, std::memory_order_relaxed);
            outSlotIndex = idx;
            return true;
        }
        CVPixelBufferRelease(outBuffer);
        outBuffer = nullptr;
    }
    slot.activeReaders.fetch_sub(1U, std::memory_order_release);
    return false;
}

void MacDisplayCaptureHub::releaseSlot(uint32_t slotIndex) noexcept {
    if (slotIndex < CAPTURE_HUB_RING_SLOTS) {
        slots_[slotIndex].activeReaders.fetch_sub(1U, std::memory_order_release);
    }
}

} // namespace satellite::screen::macos

#endif
