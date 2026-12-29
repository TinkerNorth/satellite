// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__linux__)

#include "platform/linux/screen/linux_display_capture_hub.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <thread>

namespace satellite::screen::linuxos {

bool LinuxDisplayCaptureHub::start(const DisplayCaptureHubStart& spec,
                                   std::string& /*errorDetail*/) {
    stop();
    sourceId_ = spec.sourceId;
    displayKey_ = displayKeyFromId(sourceId_);
    width_.store(0U, std::memory_order_release);
    height_.store(0U, std::memory_order_release);
    colorSpace_.store(static_cast<uint8_t>(CaptureColorSpace::SdrBgra8), std::memory_order_release);
    surfaceKind_.store(static_cast<uint8_t>(CapturedSurfaceKind::LinuxDmaBuf),
                       std::memory_order_release);
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
    running_.store(true, std::memory_order_release);
    return true;
}

void LinuxDisplayCaptureHub::stop() noexcept {
    running_.store(false, std::memory_order_release);
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        // Wait for any active reader to finish before closing FDs or clearing buffers.
        uint32_t expected = 0U;
        while (!ring_[i].slotState.compare_exchange_weak(
            expected, LinuxCapturedFrameSlot::WRITER_LOCK_BIT, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
            expected = 0U;
            std::this_thread::yield();
        }
        closeSlotFds(i);
        ring_[i].shmBytesUsed = 0U;
        ring_[i].shmPixels.clear();
        slots_[i].seq.store(0ULL, std::memory_order_release);
        slots_[i].activeReaders.store(0U, std::memory_order_release);
        ring_[i].slotState.store(0U, std::memory_order_release);
    }
    latestSeq_.store(0ULL, std::memory_order_release);
}

DisplayCaptureHubInfo LinuxDisplayCaptureHub::info() const noexcept {
    DisplayCaptureHubInfo out;
    out.sourceId = sourceId_;
    out.displayKey = displayKey_;
    out.surfaceKind =
        static_cast<CapturedSurfaceKind>(surfaceKind_.load(std::memory_order_acquire));
    out.generation = generation_.load(std::memory_order_acquire);
    out.width = width_.load(std::memory_order_acquire);
    out.height = height_.load(std::memory_order_acquire);
    out.colorSpace = static_cast<CaptureColorSpace>(colorSpace_.load(std::memory_order_acquire));
    return out;
}

void LinuxDisplayCaptureHub::reserveShmCapacity(size_t bytesPerSlot) {
    if (bytesPerSlot == 0U) return;
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        uint32_t expected = 0U;
        while (!ring_[i].slotState.compare_exchange_weak(
            expected, LinuxCapturedFrameSlot::WRITER_LOCK_BIT, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
            expected = 0U;
            std::this_thread::yield();
        }
        if (ring_[i].shmPixels.size() < bytesPerSlot) { ring_[i].shmPixels.resize(bytesPerSlot); }
        ring_[i].slotState.store(0U, std::memory_order_release);
    }
}

void LinuxDisplayCaptureHub::closeSlotFds(uint32_t slotIndex) noexcept {
    if (slotIndex >= CAPTURE_HUB_RING_SLOTS) return;
    if (ring_[slotIndex].dmabufFd >= 0) {
        ::close(ring_[slotIndex].dmabufFd);
        ring_[slotIndex].dmabufFd = -1;
    }
    if (ring_[slotIndex].fenceFd >= 0) {
        ::close(ring_[slotIndex].fenceFd);
        ring_[slotIndex].fenceFd = -1;
    }
}

bool LinuxDisplayCaptureHub::tryClaimVictimSlot(uint32_t& outIdx) noexcept {
    // Choose the oldest slot with zero readers and claim exclusive WRITER_LOCK_BIT via CAS.
    // Never reclaim a slot with active readers (prevents FD/buffer UAF under contention).
    uint32_t order[CAPTURE_HUB_RING_SLOTS]{0U, 1U, 2U, 3U};
    std::sort(std::begin(order), std::end(order), [this](uint32_t a, uint32_t b) {
        return slots_[a].seq.load(std::memory_order_acquire) <
               slots_[b].seq.load(std::memory_order_acquire);
    });
    for (const uint32_t idx : order) {
        uint32_t expected = 0U;
        if (ring_[idx].slotState.compare_exchange_strong(
                expected, LinuxCapturedFrameSlot::WRITER_LOCK_BIT, std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            outIdx = idx;
            return true;
        }
    }
    return false;
}

void LinuxDisplayCaptureHub::publishDmaBuf(int dmabufFd, int fenceFd, uint32_t width,
                                           uint32_t height, uint32_t drmFormat, uint32_t stride,
                                           uint64_t modifier, CaptureColorSpace colorSpace,
                                           uint64_t capturedAtSteadyNs) noexcept {
    if (!running_.load(std::memory_order_acquire) || dmabufFd < 0) return;
    uint32_t idx = 0U;
    if (!tryClaimVictimSlot(idx)) return;

    CapturedFrameSlotMeta& meta = slots_[idx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);

    closeSlotFds(idx);
    ring_[idx].dmabufFd = ::fcntl(dmabufFd, F_DUPFD_CLOEXEC, 0);
    ring_[idx].fenceFd = fenceFd >= 0 ? ::fcntl(fenceFd, F_DUPFD_CLOEXEC, 0) : -1;
    ring_[idx].drmFormat = drmFormat;
    ring_[idx].stride = stride;
    ring_[idx].modifier = modifier;
    ring_[idx].shmBytesUsed = 0U;

    CapturedFrameMetaCopy payload;
    payload.capturedAtSteadyNs = capturedAtSteadyNs;
    payload.width = width;
    payload.height = height;
    payload.nativeFormat = drmFormat;
    payload.colorSpace = colorSpace;
    std::atomic_thread_fence(std::memory_order_release);
    meta.storePayload(payload);
    std::atomic_thread_fence(std::memory_order_release);
    meta.seq.store(nextEven, std::memory_order_release);
    ring_[idx].slotState.store(0U, std::memory_order_release);

    surfaceKind_.store(static_cast<uint8_t>(CapturedSurfaceKind::LinuxDmaBuf),
                       std::memory_order_release);
    width_.store(width, std::memory_order_release);
    height_.store(height, std::memory_order_release);
    colorSpace_.store(static_cast<uint8_t>(colorSpace), std::memory_order_release);
    latestSlot_.store(idx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

void LinuxDisplayCaptureHub::publishShm(const uint8_t* rgba, size_t bytes, uint32_t width,
                                        uint32_t height, uint32_t stride,
                                        uint64_t capturedAtSteadyNs) noexcept {
    if (!running_.load(std::memory_order_acquire) || rgba == nullptr || bytes == 0U) return;
    uint32_t idx = 0U;
    if (!tryClaimVictimSlot(idx)) return;
    // Zero heap allocation inside noexcept hot capture callback: caller must call
    // reserveShmCapacity() on format setup; drop gracefully if capacity is insufficient.
    if (bytes > ring_[idx].shmPixels.size()) {
        ring_[idx].slotState.store(0U, std::memory_order_release);
        return;
    }

    CapturedFrameSlotMeta& meta = slots_[idx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);

    closeSlotFds(idx);
    std::memcpy(ring_[idx].shmPixels.data(), rgba, bytes);
    ring_[idx].shmBytesUsed = bytes;
    ring_[idx].stride = stride;

    CapturedFrameMetaCopy payload;
    payload.capturedAtSteadyNs = capturedAtSteadyNs;
    payload.width = width;
    payload.height = height;
    payload.colorSpace = CaptureColorSpace::SdrBgra8;
    std::atomic_thread_fence(std::memory_order_release);
    meta.storePayload(payload);
    std::atomic_thread_fence(std::memory_order_release);
    meta.seq.store(nextEven, std::memory_order_release);
    ring_[idx].slotState.store(0U, std::memory_order_release);

    surfaceKind_.store(static_cast<uint8_t>(CapturedSurfaceKind::LinuxShm),
                       std::memory_order_release);
    width_.store(width, std::memory_order_release);
    height_.store(height, std::memory_order_release);
    colorSpace_.store(static_cast<uint8_t>(CaptureColorSpace::SdrBgra8), std::memory_order_release);
    latestSlot_.store(idx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

bool LinuxDisplayCaptureHub::acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                                               CapturedFrameMetaCopy& outMeta, int& outDupDmabufFd,
                                               int& outDupFenceFd, const uint8_t** outShmData,
                                               size_t* outShmBytes, uint32_t* outStride,
                                               uint64_t* outModifier) noexcept {
    outDupDmabufFd = -1;
    outDupFenceFd = -1;
    if (outShmData != nullptr) *outShmData = nullptr;
    if (outShmBytes != nullptr) *outShmBytes = 0U;
    if (outStride != nullptr) *outStride = 0U;
    if (outModifier != nullptr) *outModifier = 0ULL;

    const uint64_t latest = latestSeq_.load(std::memory_order_acquire);
    if (latest == 0ULL || latest <= minSeq) return false;
    const uint32_t idx = latestSlot_.load(std::memory_order_acquire) % CAPTURE_HUB_RING_SLOTS;

    // Atomically increment reader count ONLY if writer bit is clear.
    uint32_t cur = ring_[idx].slotState.load(std::memory_order_acquire);
    for (;;) {
        if ((cur & LinuxCapturedFrameSlot::WRITER_LOCK_BIT) != 0U) return false;
        if (ring_[idx].slotState.compare_exchange_weak(cur, cur + 1U, std::memory_order_acq_rel,
                                                       std::memory_order_acquire)) {
            break;
        }
    }

    CapturedFrameSlotMeta& slot = slots_[idx];
    const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1ULL) == 0ULL && s1 != 0ULL && s1 > minSeq) {
        slot.loadPayload(outMeta);
        const int fd = ring_[idx].dmabufFd;
        const int fence = ring_[idx].fenceFd;
        if (fd >= 0) outDupDmabufFd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (fence >= 0) outDupFenceFd = ::fcntl(fence, F_DUPFD_CLOEXEC, 0);
        if (outShmData != nullptr && ring_[idx].shmBytesUsed > 0U) {
            *outShmData = ring_[idx].shmPixels.data();
        }
        if (outShmBytes != nullptr) *outShmBytes = ring_[idx].shmBytesUsed;
        if (outStride != nullptr) *outStride = ring_[idx].stride;
        if (outModifier != nullptr) *outModifier = ring_[idx].modifier;
        outMeta.seq = s1;
        outSlotIndex = idx;
        return true;
    }
    ring_[idx].slotState.fetch_sub(1U, std::memory_order_release);
    return false;
}

void LinuxDisplayCaptureHub::releaseSlot(uint32_t slotIndex) noexcept {
    if (slotIndex < CAPTURE_HUB_RING_SLOTS) {
        ring_[slotIndex].slotState.fetch_sub(1U, std::memory_order_release);
    }
}

} // namespace satellite::screen::linuxos

#endif
