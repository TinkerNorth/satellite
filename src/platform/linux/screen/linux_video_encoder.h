// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal video encoder interface shared by NVENC, VA-API, Vulkan Video, and
// OpenH264 runtime-loaded Linux encoders.
#pragma once

#include "core/screen/picture_port.h"
#include "platform/linux/screen/linux_capture.h"

#include <cstdint>
#include <span>

namespace satellite::screen::linuxos {

struct LinuxEncodeRequest {
    const CapturedFrame& frame;
    const PictureOrder& order;
    bool keyframe = false;
    bool stillAgain = false;
};

enum class LinuxEncodeStatus : uint8_t {
    Ok,
    LeftOut,
    Cannot,
    Failed,
};

struct LinuxEncodeResult {
    LinuxEncodeStatus status = LinuxEncodeStatus::Failed;
    std::span<const uint8_t> annexB;
    int64_t code = 0;
};

class ILinuxVideoEncoder {
  public:
    virtual ~ILinuxVideoEncoder() = default;
    virtual PictureStartResult start(const PictureStart& what, uint32_t srcWidth,
                                     uint32_t srcHeight) = 0;
    virtual LinuxEncodeResult encode(const LinuxEncodeRequest& req) = 0;
    virtual bool reconfigureBitrate(uint64_t bitsPerSecond) = 0;
    virtual void stop() = 0;
    virtual bool supportsDmaBuf() const noexcept { return false; }
    virtual bool isHdr10Active() const noexcept { return false; }
    virtual uint32_t maxReferenceDistance() const noexcept { return 1; }
};

} // namespace satellite::screen::linuxos
