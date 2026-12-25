// SPDX-License-Identifier: LGPL-3.0-or-later

// VA-API hardware video encoder via runtime-loaded libva.so.2 + libva-drm.so.2.
// Supports AMD Mesa VCN/VCE and Intel iHD/i965 across /dev/dri/renderD*,
// zero-copy DRM PRIME 2 DMA-BUF import into VA-API VPP (BT.709 limited-range
// NV12 scaling), low-power EncSliceLP preference, CBR 1-frame HRD, 0 B-frames,
// packed SPS/PPS/VPS headers, dynamic bitrate reconfigure, and Fedora
// patent-stripped Mesa detection.
#pragma once

#include "core/screen/linux_picture_policy.h"
#include "platform/linux/screen/linux_video_encoder.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen::linuxos {

// Scans /dev/dri/renderD* via runtime-loaded libva/libva-drm, tagging the
// capture-GPU matching node and reporting Fedora stock-Mesa codec splits.
std::vector<LinuxRenderNodeProbe> probeVaapiNodes(std::string_view captureRenderNode);

class VaapiEncoder final : public ILinuxVideoEncoder {
  public:
    explicit VaapiEncoder(std::string renderNodePath);
    ~VaapiEncoder() override;
    VaapiEncoder(const VaapiEncoder&) = delete;
    VaapiEncoder& operator=(const VaapiEncoder&) = delete;

    PictureStartResult start(const PictureStart& what, uint32_t srcWidth,
                             uint32_t srcHeight) override;
    LinuxEncodeResult encode(const LinuxEncodeRequest& req) override;
    bool reconfigureBitrate(uint64_t bitsPerSecond) override;
    void stop() override;
    bool supportsDmaBuf() const noexcept override { return true; }
    uint32_t maxReferenceDistance() const noexcept override { return 1; }

  private:
    std::string renderNodePath_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
