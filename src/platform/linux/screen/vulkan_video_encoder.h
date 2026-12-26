// SPDX-License-Identifier: LGPL-3.0-or-later

// Vulkan Video Encode (VK_KHR_video_encode_queue + VK_KHR_video_encode_h264 /
// VK_KHR_video_encode_h265) via runtime-loaded libvulkan.so.1.
// Works across Mesa RADV (AMD), Mesa ANV (Intel), and NVIDIA drivers, immune to
// distro VA-API codec packaging splits.
#pragma once

#include "platform/linux/screen/linux_video_encoder.h"

#include <cstdint>
#include <memory>
#include <string>

namespace satellite::screen::linuxos {

struct VulkanVideoProbeInfo {
    bool available = false;
    std::string gpuName;
    uint32_t vendorId = 0;
    uint32_t encodeQueueFamily = 0;
    bool supportsH264 = false;
    bool supportsHevc = false;
    uint32_t maxWidth = 4096;
    uint32_t maxHeight = 2160;
};

VulkanVideoProbeInfo probeVulkanVideoLinux();

class VulkanVideoEncoder final : public ILinuxVideoEncoder {
  public:
    VulkanVideoEncoder();
    ~VulkanVideoEncoder() override;
    VulkanVideoEncoder(const VulkanVideoEncoder&) = delete;
    VulkanVideoEncoder& operator=(const VulkanVideoEncoder&) = delete;

    PictureStartResult start(const PictureStart& what, uint32_t srcWidth,
                             uint32_t srcHeight) override;
    LinuxEncodeResult encode(const LinuxEncodeRequest& req) override;
    bool reconfigureBitrate(uint64_t bitsPerSecond) override;
    void stop() override;
    bool supportsDmaBuf() const noexcept override { return false; }
    uint32_t maxReferenceDistance() const noexcept override { return 1; }

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
