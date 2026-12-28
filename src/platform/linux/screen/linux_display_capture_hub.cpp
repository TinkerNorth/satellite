// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__linux__)

#include "platform/linux/screen/linux_display_capture_hub.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace satellite::screen::linuxos {

bool LinuxDisplayCaptureHub::start(const DisplayCaptureHubStart& spec,
                                   std::string& /*errorDetail*/) {
    stop();
    info_ = {};
    info_.sourceId = spec.sourceId;
    info_.displayKey = displayKeyFromId(spec.sourceId);
    info_.surfaceKind = CapturedSurfaceKind::LinuxDmaBuf;
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
    running_.store(true, std::memory_order_release);
    return true;
}

void LinuxDisplayCaptureHub::stop() noexcept {
    running_.store(false, std::memory_order_release);
    for (uint32_t i = 0U; i < CAPTURE_HUB_RING_SLOTS; ++i) {
        closeSlotFds(i);
        ring_[i].shmPixels.clear();
        slots_[i].seq.store(0ULL, std::memory_order_release);
        slots_[i].activeReaders.store(0U, std::memory_order_release);
    }
    latestSeq_.store(0ULL, std::memory_order_release);
}

DisplayCaptureHubInfo LinuxDisplayCaptureHub::info() const noexcept {
    DisplayCaptureHubInfo out = info_;
    out.generation = generation_.load(std::memory_order_acquire);
    return out;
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

uint32_t LinuxDisplayCaptureHub::chooseVictimSlot() const noexcept {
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

void LinuxDisplayCaptureHub::publishDmaBuf(int dmabufFd, int fenceFd, uint32_t width,
                                           uint32_t height, uint32_t drmFormat, uint32_t stride,
                                           uint64_t modifier, CaptureColorSpace colorSpace,
                                           uint64_t capturedAtSteadyNs) noexcept {
    if (!running_.load(std::memory_order_acquire) || dmabufFd < 0) return;
    const uint32_t idx = chooseVictimSlot();
    CapturedFrameSlotMeta& meta = slots_[idx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);

    closeSlotFds(idx);
    ring_[idx].dmabufFd = ::fcntl(dmabufFd, F_DUPFD_CLOEXEC, 0);
    ring_[idx].fenceFd = fenceFd >= 0 ? ::fcntl(fenceFd, F_DUPFD_CLOEXEC, 0) : -1;
    ring_[idx].drmFormat = drmFormat;
    ring_[idx].stride = stride;
    ring_[idx].modifier = modifier;

    meta.capturedAtSteadyNs = capturedAtSteadyNs;
    meta.width = width;
    meta.height = height;
    meta.nativeFormat = drmFormat;
    meta.colorSpace = colorSpace;
    meta.seq.store(nextEven, std::memory_order_release);

    info_.surfaceKind = CapturedSurfaceKind::LinuxDmaBuf;
    info_.width = width;
    info_.height = height;
    info_.colorSpace = colorSpace;
    latestSlot_.store(idx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

void LinuxDisplayCaptureHub::publishShm(const uint8_t* rgba, size_t bytes, uint32_t width,
                                        uint32_t height, uint32_t stride,
                                        uint64_t capturedAtSteadyNs) noexcept {
    if (!running_.load(std::memory_order_acquire) || rgba == nullptr || bytes == 0U) return;
    const uint32_t idx = chooseVictimSlot();
    CapturedFrameSlotMeta& meta = slots_[idx];
    const uint64_t nextEven = latestSeq_.load(std::memory_order_relaxed) + 2ULL;
    meta.seq.store(nextEven - 1ULL, std::memory_order_release);

    closeSlotFds(idx);
    ring_[idx].shmPixels.resize(bytes);
    std::memcpy(ring_[idx].shmPixels.data(), rgba, bytes);
    ring_[idx].stride = stride;

    meta.capturedAtSteadyNs = capturedAtSteadyNs;
    meta.width = width;
    meta.height = height;
    meta.colorSpace = CaptureColorSpace::SdrBgra8;
    meta.seq.store(nextEven, std::memory_order_release);

    info_.surfaceKind = CapturedSurfaceKind::LinuxShm;
    info_.width = width;
    info_.height = height;
    latestSlot_.store(idx, std::memory_order_release);
    latestSeq_.store(nextEven, std::memory_order_release);
}

bool LinuxDisplayCaptureHub::acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex,
                                               CapturedFrameSlotMeta& outMeta, int& outDupDmabufFd,
                                               int& outDupFenceFd) noexcept {
    outDupDmabufFd = -1;
    outDupFenceFd = -1;
    const uint64_t latest = latestSeq_.load(std::memory_order_acquire);
    if (latest == 0ULL || latest <= minSeq) return false;
    const uint32_t idx = latestSlot_.load(std::memory_order_acquire) % CAPTURE_HUB_RING_SLOTS;
    CapturedFrameSlotMeta& slot = slots_[idx];
    slot.activeReaders.fetch_add(1U, std::memory_order_acq_rel);
    const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1ULL) == 0ULL && s1 != 0ULL) {
        outMeta.capturedAtSteadyNs = slot.capturedAtSteadyNs;
        outMeta.width = slot.width;
        outMeta.height = slot.height;
        outMeta.nativeFormat = slot.nativeFormat;
        outMeta.colorSpace = slot.colorSpace;
        const int fd = ring_[idx].dmabufFd;
        const int fence = ring_[idx].fenceFd;
        if (fd >= 0) outDupDmabufFd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (fence >= 0) outDupFenceFd = ::fcntl(fence, F_DUPFD_CLOEXEC, 0);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) == s1) {
            outMeta.seq.store(s1, std::memory_order_relaxed);
            outSlotIndex = idx;
            return true;
        }
        if (outDupDmabufFd >= 0) ::close(outDupDmabufFd);
        if (outDupFenceFd >= 0) ::close(outDupFenceFd);
        outDupDmabufFd = -1;
        outDupFenceFd = -1;
    }
    slot.activeReaders.fetch_sub(1U, std::memory_order_release);
    return false;
}

void LinuxDisplayCaptureHub::releaseSlot(uint32_t slotIndex) noexcept {
    if (slotIndex < CAPTURE_HUB_RING_SLOTS) {
        slots_[slotIndex].activeReaders.fetch_sub(1U, std::memory_order_release);
    }
}

} // namespace satellite::screen::linuxos

#endif
