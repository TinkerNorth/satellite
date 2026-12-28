// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux zero-copy DisplayCaptureHub: 4-slot DMA-BUF (dup'd fd + sync_file) /
// SHM ring with lock-free seqlock slot metadata so N concurrent encode
// pipelines share one captured display frame with zero extra copies.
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
    int dmabufFd = -1;
    int fenceFd = -1;
    uint32_t drmFormat = 0;
    uint32_t stride = 0;
    uint64_t modifier = 0;
    std::vector<uint8_t> shmPixels; // fallback when DMA-BUF is unavailable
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
    DisplayCaptureHubInfo info() const noexcept override;
    void setCursorSink(ICursorSink* sink) noexcept override {
        cursorSink_.store(sink, std::memory_order_release);
    }
    uint64_t latestFrameSequence() const noexcept override {
        return latestSeq_.load(std::memory_order_acquire);
    }
    void* nativeHubPointer() noexcept override { return this; }

    // Producer push (called from PipeWire/Wayland/X11 capture callback):
    // Duplicates dmabufFd + fenceFd via F_DUPFD_CLOEXEC into the victim slot.
    void publishDmaBuf(int dmabufFd, int fenceFd, uint32_t width, uint32_t height,
                       uint32_t drmFormat, uint32_t stride, uint64_t modifier,
                       CaptureColorSpace colorSpace, uint64_t capturedAtSteadyNs) noexcept;
    void publishShm(const uint8_t* rgba, size_t bytes, uint32_t width, uint32_t height,
                    uint32_t stride, uint64_t capturedAtSteadyNs) noexcept;

    // Consumer acquire/release:
    bool acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex, CapturedFrameSlotMeta& outMeta,
                           int& outDupDmabufFd, int& outDupFenceFd) noexcept;
    void releaseSlot(uint32_t slotIndex) noexcept;

  private:
    uint32_t chooseVictimSlot() const noexcept;
    void closeSlotFds(uint32_t slotIndex) noexcept;

    DisplayCaptureHubInfo info_{};
    std::array<LinuxCapturedFrameSlot, CAPTURE_HUB_RING_SLOTS> ring_{};
    std::array<CapturedFrameSlotMeta, CAPTURE_HUB_RING_SLOTS> slots_{};
    std::atomic<ICursorSink*> cursorSink_{nullptr};
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> latestSeq_{0};
    std::atomic<uint32_t> latestSlot_{0};
    std::atomic<bool> running_{false};
};

} // namespace satellite::screen::linuxos

#endif
