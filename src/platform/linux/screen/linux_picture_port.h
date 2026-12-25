// SPDX-License-Identifier: LGPL-3.0-or-later

// Unified Linux IPicturePort combining Wayland Portal+PipeWire / X11 capture
// with the NVENC -> VA-API -> Vulkan Video -> OpenH264 encoder cascade.
#pragma once

#include "core/screen/linux_picture_policy.h"
#include "core/screen/picture_port.h"
#include "net/timed_wake.h"
#include "platform/linux/screen/linux_capture.h"
#include "platform/linux/screen/linux_video_encoder.h"
#include "platform/linux/screen/portal_pipewire_capture.h"
#include "platform/linux/screen/x11_capture.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::linuxos {

class LinuxPicturePort final : public IPicturePort {
  public:
    using LoadTokenFn = std::function<std::string()>;
    using SaveTokenFn = std::function<void(const std::string&)>;

    LinuxPicturePort(LoadTokenFn loadToken, SaveTokenFn saveToken);
    ~LinuxPicturePort() override { LinuxPicturePort::stop(); }
    LinuxPicturePort(const LinuxPicturePort&) = delete;
    LinuxPicturePort& operator=(const LinuxPicturePort&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;
    void orderChanged() noexcept override { wake_.notify(); }
    PictureSupport requestConsent() override;

  private:
    LinuxPictureDecision probeInternal() const;
    std::unique_ptr<ILinuxVideoEncoder> createEncoderCascade(const LinuxEncoderInventory& inv,
                                                             const PictureStart& what,
                                                             uint32_t srcW, uint32_t srcH,
                                                             PictureStartResult& outRes);
    void runPipeline(IPictureSink& sink);
    void releaseLatestDmaBufLocked() noexcept;

    LoadTokenFn loadToken_;
    SaveTokenFn saveToken_;
    PortalPipeWireCapture portalCapture_;
    X11Capture x11Capture_;

    std::mutex cbMtx_;
    std::function<void()> changed_;

    satellite::TimedWake wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> blocked_{false};
    std::atomic<bool> captureFailed_{false};
    std::atomic<int64_t> captureErrorCode_{0};

    // Frame handoff between capture callback and encode thread (single-slot latest-wins).
    std::mutex frameMtx_;
    std::vector<uint8_t> latestCpuBytes_;
    CapturedFrame latestFrame_;
    bool hasFrame_ = false;
    bool freshFrame_ = false;

    ILinuxCapture* activeCapture_ = nullptr;
    std::unique_ptr<ILinuxVideoEncoder> activeEncoder_;
    std::thread encodeThread_;
};

} // namespace satellite::screen::linuxos
