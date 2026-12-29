// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux zero-copy DisplayCaptureHub: 4-slot DMA-BUF (dup'd fd + sync_file) /
// pre-allocated SHM ring with lock-free atomic CAS reader/writer slot claims
// and atomic seqlock metadata (zero FD UAF, zero hot-path allocs).
#pragma once

#if defined(__linux__)

#include "core/screen/display_capture_hub.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace satellite::screen::linuxos {

struct LinuxCapturedFrameSlot {
    static constexpr uint32_t WRITER_LOCK_BIT = 0x80000000U;
    std::atomic<uint32_t> slotState{0}; // bit 31 = writer active, bits 0..30 = reader count
    int dmabufFd = -1;
    int fenceFd = -1;
    uint32_t drmFormat = 0;
    uint32_t stride = 0;
    uint64_t modifier = 0;
    size_t shmBytesUsed = 0;
    std::vector<uint8_t> shmPixels; // pre-allocated off hot path via reserveShmCapacity()
};

class LinuxDisplayCaptureHub final : public IDisplayCaptureHub {
  public:
    LinuxDisplayCaptureHub() = default;
    ~LinuxDisplayCaptureHub() override { stop(); }
    LinuxDisplayCaptureHub(const LinuxDisplayCaptureHub&) = delete;
    LinuxDisplayCaptureHub& operator=(const LinuxDisplayCaptureHub&) = delete;

    bool start(const DisplayCaptureHubStart& spec, std::string& errorDetail) override;
    void stop() noexcept override;
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }
    uint64_t generation() const noexcept override {
        return generation_.load(std::memory_order_acquire);
    }
    DisplayCaptureHubInfo info() const override;
    void setCursorSink(ICursorSink* sink) noexcept override {
        cursorSink_.store(sink, std::memory_order_release);
    }
    uint64_t latestFrameSequence() const noexcept override {
        return latestSeq_.load(std::memory_order_acquire);
    }
    void* nativeHubPointer() noexcept override { return this; }

    // Cold-path pre-allocation for SHM fallback slots so publishShm() never allocates.
    void reserveShmCapacity(size_t bytesPerSlot);

    // Producer push (called from PipeWire/Wayland/X11 capture callback):
    // Claims an uncontested slot via CAS, duplicates dmabufFd + fenceFd via F_DUPFD_CLOEXEC.
    void publishDmaBuf(int dmabufFd, int fenceFd, uint32_t width, uint32_t height,
                       uint32_t drmFormat, uint32_t stride, uint64_t modifier,
                       CaptureColorSpace colorSpace, uint64_t capturedAtSteadyNs) noexcept;
    void publishShm(const uint8_t* rgba, size_t bytes, uint32_t width, uint32_t height,
                    uint32_t stride, uint64_t capturedAtSteadyNs) noexcept;

    // Consumer acquire/release (returns false if no newer frame or slot currently writing).
    bool acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex, CapturedFrameMetaCopy& outMeta,
                           int& outDupDmabufFd, int& outDupFenceFd,
                           const uint8_t** outShmData = nullptr, size_t* outShmBytes = nullptr,
                           uint32_t* outStride = nullptr, uint64_t* outModifier = nullptr) noexcept;
    void releaseSlot(uint32_t slotIndex) noexcept;

  private:
    bool tryClaimVictimSlot(uint32_t& outIdx) noexcept;
    void closeSlotFds(uint32_t slotIndex) noexcept;

    std::string sourceId_;
    uint32_t displayKey_ = 0U;
    std::array<LinuxCapturedFrameSlot, CAPTURE_HUB_RING_SLOTS> ring_{};
    std::array<CapturedFrameSlotMeta, CAPTURE_HUB_RING_SLOTS> slots_{};
    std::atomic<ICursorSink*> cursorSink_{nullptr};
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> latestSeq_{0};
    std::atomic<uint32_t> latestSlot_{0};
    std::atomic<uint32_t> width_{0};
    std::atomic<uint32_t> height_{0};
    std::atomic<uint8_t> colorSpace_{static_cast<uint8_t>(CaptureColorSpace::SdrBgra8)};
    std::atomic<uint8_t> surfaceKind_{static_cast<uint8_t>(CapturedSurfaceKind::LinuxDmaBuf)};
    std::atomic<bool> running_{false};
};

} // namespace satellite::screen::linuxos

#endif
