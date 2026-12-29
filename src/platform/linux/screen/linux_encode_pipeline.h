// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux per-profile IEncodePipeline consuming zero-copy DMA-BUF + sync_file
// frames from LinuxDisplayCaptureHub and encoding via NvencLinuxEncoder,
// VaapiEncoder, or OpenH264LinuxEncoder on ThreadRole::ScreenPicture.
#pragma once

#if defined(__linux__)

#include "core/screen/display_capture_hub.h"
#include "platform/linux/screen/linux_display_capture_hub.h"
#include "platform/linux/screen/linux_video_encoder.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace satellite::screen::linuxos {

class LinuxEncodePipeline final : public IEncodePipeline {
  public:
    LinuxEncodePipeline() = default;
    ~LinuxEncodePipeline() override { stop(); }
    LinuxEncodePipeline(const LinuxEncodePipeline&) = delete;
    LinuxEncodePipeline& operator=(const LinuxEncodePipeline&) = delete;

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
    bool openEncoder(uint32_t srcW, uint32_t srcH, std::string& errorDetail);
    void workerLoop();

    LinuxDisplayCaptureHub* hub_ = nullptr;
    EncodePipelineStart spec_{};
    IPictureSink* sink_ = nullptr;
    std::unique_ptr<ILinuxVideoEncoder> encoder_;
    std::atomic<uint64_t> targetBps_{20'000'000ULL};
    std::atomic<bool> keyframeRequested_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace satellite::screen::linuxos

#endif
