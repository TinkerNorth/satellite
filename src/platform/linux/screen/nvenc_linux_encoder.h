// SPDX-License-Identifier: LGPL-3.0-or-later

// NVIDIA NVENC hardware encoder on Linux via runtime-loaded libnvidia-encode.so.1
// and libcuda.so.1 (official MIT nvEncodeAPI.h ABI, zero compile-time SDK or
// link-time driver dependency).
//
// Supports H.264 and HEVC, P1 / Ultra Low Latency tuning, CBR 1-frame VBV,
// 0 B-frames, infinite GOP, no filler data, zero-copy CUDA external memory
// DMA-BUF import (or mapped NV12 upload), and dynamic bitrate reconfigure.
#pragma once

#include "platform/linux/screen/linux_video_encoder.h"

#include <cstdint>
#include <memory>
#include <string>

namespace satellite::screen::linuxos {

struct NvencProbeInfo {
    bool available = false;
    std::string gpuName;
    bool supportsH264 = false;
    bool supportsHevc = false;
    bool supportsHevcMain10 = false;
    bool supportsAv1_10Bit = false;
    uint32_t maxLtrFrames = 0;
    uint32_t maxWidth = 4096;
    uint32_t maxHeight = 4096;
};

NvencProbeInfo probeNvencLinux();

class NvencLinuxEncoder final : public ILinuxVideoEncoder {
  public:
    NvencLinuxEncoder();
    ~NvencLinuxEncoder() override;
    NvencLinuxEncoder(const NvencLinuxEncoder&) = delete;
    NvencLinuxEncoder& operator=(const NvencLinuxEncoder&) = delete;

    PictureStartResult start(const PictureStart& what, uint32_t srcWidth,
                             uint32_t srcHeight) override;
    LinuxEncodeResult encode(const LinuxEncodeRequest& req) override;
    bool reconfigureBitrate(uint64_t bitsPerSecond) override;
    void stop() override;
    // PipeWire delivers tiled BGRx DMA-BUFs on Wayland; request mappable
    // MemFd/MemPtr buffers so NVENC never receives an unmappable tiled surface.
    bool supportsDmaBuf() const noexcept override { return false; }
    uint32_t maxReferenceDistance() const noexcept override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
