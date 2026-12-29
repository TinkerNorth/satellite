// SPDX-License-Identifier: LGPL-3.0-or-later

// Unified Linux IPicturePort combining Wayland Portal+PipeWire / X11 capture
// with the NVENC -> VA-API -> Vulkan Video -> OpenH264 encoder cascade.
#pragma once

#include "core/screen/linux_picture_policy.h"
#include "core/screen/linux_zerocopy_ladder.h"
#include "core/screen/picture_port.h"
#include "core/sys/timed_wake.h"
#include "platform/linux/screen/linux_capture.h"
#include "platform/linux/screen/linux_display_topology.h"
#include "platform/linux/screen/linux_vdisplay.h"
#include "platform/linux/screen/linux_video_encoder.h"
#include "platform/linux/screen/portal_pipewire_capture.h"
#include "platform/linux/screen/wayland_image_copy_capture.h"
#include "platform/linux/screen/x11_capture.h"

#include <array>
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

    LinuxPicturePort(LoadTokenFn loadToken, SaveTokenFn saveToken,
                     std::shared_ptr<LinuxVirtualDisplayPort> vdisplay = nullptr,
                     std::shared_ptr<LinuxDisplayTopologyPort> topology = nullptr);
    ~LinuxPicturePort() override { LinuxPicturePort::stop(); }
    LinuxPicturePort(const LinuxPicturePort&) = delete;
    LinuxPicturePort& operator=(const LinuxPicturePort&) = delete;

    PictureSupport support() override;
    PictureStartResult start(const PictureStart& what, IPictureSink& sink) override;
    PictureStartResult reconfigure(const PictureStart& next, IPictureSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;
    void orderChanged() noexcept override { wake_.notify(); }
    PictureSupport requestConsent() override;
    bool restorePhysicalDisplays() override;

  private:
    LinuxPictureDecision probeInternal() const;
    std::unique_ptr<ILinuxVideoEncoder> createEncoderCascade(const LinuxEncoderInventory& inv,
                                                             const PictureStart& what,
                                                             uint32_t srcW, uint32_t srcH,
                                                             PictureStartResult& outRes);
    void runPipeline(IPictureSink& sink);

    // Lock-free 3-slot triple buffer between single capture producer and
    // single encode consumer (zero mutex, single CPU copy, zero second fcntl).
    struct FrameSlot {
        CapturedFrame frame;
        std::vector<uint8_t> cpuBytes;

        void releaseDmaBuf() noexcept;
    };
    static constexpr uint32_t SLOT_FRESH_BIT = 0x80U;
    static constexpr uint32_t SLOT_POPULATED_BIT = 0x40U;
    static constexpr uint32_t SLOT_INDEX_MASK = 0x03U;

    LoadTokenFn loadToken_;
    SaveTokenFn saveToken_;
    std::shared_ptr<LinuxVirtualDisplayPort> vdisplay_;
    std::shared_ptr<LinuxDisplayTopologyPort> topology_;
    PortalPipeWireCapture portalCapture_;
    WaylandImageCopyCapture waylandCapture_;
    X11Capture x11Capture_;

    std::mutex cbMtx_;
    std::function<void()> changed_;

    satellite::TimedWake wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> blocked_{false};
    std::atomic<bool> captureFailed_{false};
    std::atomic<int64_t> captureErrorCode_{0};

    std::array<FrameSlot, 3> slots_{};
    uint32_t writeSlot_ = 0U;             // capture thread only
    uint32_t readSlot_ = 2U;              // encode thread only
    bool hasReadFrame_ = false;           // preserved across in-place reconfigure
    std::atomic<uint32_t> readySlot_{1U}; // shared atomic swap slot + flags
    bool activeHdr10_ = false;
    bool usingVirtualDisplay_ = false;
    bool blankPhysicalRequested_ = false;
    bool blankPhysicalSupported_ = false;
    PictureStart activeStart_{};
    std::string activeVirtualDisplayId_;
    LinuxZeroCopyLadder zeroCopyLadder_;

    ILinuxCapture* activeCapture_ = nullptr;
    std::unique_ptr<ILinuxVideoEncoder> activeEncoder_;
    std::thread encodeThread_;
    satellite::TimedWake blankWake_;
    std::atomic<bool> blankTrigger_{false};
    std::atomic<bool> blankStop_{false};
    std::thread blankThread_;
};

} // namespace satellite::screen::linuxos
