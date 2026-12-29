// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS zero-copy DisplayCaptureHub: 4-slot IOSurface-backed CVPixelBufferRef
// ring with atomic CAS reader/writer slot claims (zero CVPixelBuffer UAF) and
// atomic seqlock metadata. Fan-out is zero-copy CVPixelBufferRetain.
#pragma once

#if defined(__APPLE__)

#include "core/screen/display_capture_hub.h"

#include <CoreVideo/CoreVideo.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

namespace satellite::screen::macos {

class MacDisplayCaptureHub final : public IDisplayCaptureHub {
  public:
    static constexpr uint32_t WRITER_LOCK_BIT = 0x80000000U;

    MacDisplayCaptureHub() = default;
    ~MacDisplayCaptureHub() override { stop(); }
    MacDisplayCaptureHub(const MacDisplayCaptureHub&) = delete;
    MacDisplayCaptureHub& operator=(const MacDisplayCaptureHub&) = delete;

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

    // Retains `pixelBuffer` into an uncontested victim slot (zero-copy IOSurface share).
    void publishPixelBuffer(CVPixelBufferRef pixelBuffer, CaptureColorSpace colorSpace,
                            uint64_t capturedAtSteadyNs) noexcept;

    // Retains and returns the newest CVPixelBufferRef; caller must call
    // CVPixelBufferRelease(outBuffer) and releaseSlot(outSlotIndex).
    bool acquireLatestSlot(uint64_t minSeq, uint32_t& outSlotIndex, CapturedFrameMetaCopy& outMeta,
                           CVPixelBufferRef& outBuffer) noexcept;
    void releaseSlot(uint32_t slotIndex) noexcept;

  private:
    bool tryClaimVictimSlot(uint32_t& outIdx) noexcept;

    std::string sourceId_;
    uint32_t displayKey_ = 0U;
    std::array<std::atomic<uint32_t>, CAPTURE_HUB_RING_SLOTS> slotStates_{};
    std::array<CVPixelBufferRef, CAPTURE_HUB_RING_SLOTS> buffers_{};
    std::array<CapturedFrameSlotMeta, CAPTURE_HUB_RING_SLOTS> slots_{};
    std::atomic<ICursorSink*> cursorSink_{nullptr};
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> latestSeq_{0};
    std::atomic<uint32_t> latestSlot_{0};
    std::atomic<uint32_t> width_{0};
    std::atomic<uint32_t> height_{0};
    std::atomic<uint8_t> colorSpace_{static_cast<uint8_t>(CaptureColorSpace::SdrBgra8)};
    std::atomic<bool> running_{false};
};

} // namespace satellite::screen::macos

#endif
