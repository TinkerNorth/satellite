// SPDX-License-Identifier: LGPL-3.0-or-later

// Software H.264 encoder fallback via runtime-loaded libopenh264.so (BSD-2-Clause,
// shipped on Fedora/Ubuntu/Debian/Flatpak). Keeps VMs, llvmpipe, and stock-Mesa
// Linux desktops working out of the box with RC_BITRATE_MODE, bEnableFrameSkip=false,
// LTR references, tiny `Again` frames, and zero hard link dependencies.
#pragma once

#include "platform/linux/screen/linux_video_encoder.h"

#include <memory>

namespace satellite::screen::linuxos {

bool probeOpenH264Linux() noexcept;

class OpenH264LinuxEncoder final : public ILinuxVideoEncoder {
  public:
    OpenH264LinuxEncoder();
    ~OpenH264LinuxEncoder() override;
    OpenH264LinuxEncoder(const OpenH264LinuxEncoder&) = delete;
    OpenH264LinuxEncoder& operator=(const OpenH264LinuxEncoder&) = delete;

    PictureStartResult start(const PictureStart& what, uint32_t srcWidth,
                             uint32_t srcHeight) override;
    LinuxEncodeResult encode(const LinuxEncodeRequest& req) override;
    bool reconfigureBitrate(uint64_t bitsPerSecond) override;
    void stop() override;
    bool supportsDmaBuf() const noexcept override { return false; }
    uint32_t maxReferenceDistance() const noexcept override { return 2; }

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace satellite::screen::linuxos
