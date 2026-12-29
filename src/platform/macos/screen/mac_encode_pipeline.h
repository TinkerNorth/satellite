// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS per-profile IEncodePipeline consuming zero-copy CVPixelBufferRetain frames
// from MacDisplayCaptureHub and encoding via VideoToolbox VTCompressionSession.
#pragma once

#if defined(__APPLE__)

#include "core/screen/display_capture_hub.h"
#include "platform/macos/screen/mac_display_capture_hub.h"

#include <VideoToolbox/VideoToolbox.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::macos {

class MacEncodePipeline final : public IEncodePipeline {
  public:
    MacEncodePipeline() = default;
    ~MacEncodePipeline() override { stop(); }
    MacEncodePipeline(const MacEncodePipeline&) = delete;
    MacEncodePipeline& operator=(const MacEncodePipeline&) = delete;

    bool start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec, IPictureSink& sink,
               std::string& errorDetail) override;
    void stop() noexcept override;
    void setTargetBitrate(uint64_t bps) noexcept override {
        targetBps_.store(bps, std::memory_order_release);
    }
    void requestKeyframe() noexcept override {
        keyframeRequested_.store(true, std::memory_order_release);
    }
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

  private:
    bool openVtSession(std::string& errorDetail);
    void closeVtSession() noexcept;
    void workerLoop();

    MacDisplayCaptureHub* hub_ = nullptr;
    EncodePipelineStart spec_{};
    IPictureSink* sink_ = nullptr;
    VTCompressionSessionRef session_ = nullptr;
    std::vector<uint8_t> annexBScratch_;
    std::atomic<uint64_t> targetBps_{20'000'000ULL};
    std::atomic<bool> keyframeRequested_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace satellite::screen::macos

#endif
