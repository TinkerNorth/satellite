// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure Linux zero-copy capture ladder with strike-budget demotion:
//   ext-image-copy-capture-v1 + DMA-BUF -> PipeWire DMA-BUF ->
//   PipeWire MemFd -> CPU SHM.
// Also selects explicit (drm_syncobj) vs implicit (DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
// fence synchronization before GPU encoder import. Zero OS headers.
#pragma once

#include <cstdint>

namespace satellite::screen {

inline constexpr uint32_t LINUX_ZEROCOPY_STRIKE_BUDGET = 3U;

enum class LinuxCapturePath : uint8_t {
    None = 0,
    ExtImageCopyDmaBuf = 1,
    PipeWireDmaBuf = 2,
    PipeWireMemFd = 3,
    ShmCpu = 4,
};

enum class DmaBufFenceMode : uint8_t {
    None = 0,
    ExplicitDrmSyncObj = 1,
    ImplicitSyncFile = 2,
};

const char* linuxCapturePathName(LinuxCapturePath path) noexcept;
const char* dmaBufFenceModeName(DmaBufFenceMode mode) noexcept;

struct LinuxZeroCopyCapabilities {
    bool hasExtImageCopy = false;
    bool hasDmaBuf = false;
    bool hasExplicitSyncObj = false;
    bool hasImplicitSyncFile = true;
    bool hasPipeWireDmaBuf = false;
    bool hasPipeWireMemFd = false;
    bool hasShm = false;
    bool encoderSupportsDmaBuf = false;
};

class LinuxZeroCopyLadder {
  public:
    explicit LinuxZeroCopyLadder(const LinuxZeroCopyCapabilities& caps = {}) noexcept;

    void reset(const LinuxZeroCopyCapabilities& caps) noexcept;

    LinuxCapturePath currentPath() const noexcept { return current_; }
    DmaBufFenceMode fenceMode() const noexcept;
    bool isZeroCopy() const noexcept {
        return current_ == LinuxCapturePath::ExtImageCopyDmaBuf ||
               current_ == LinuxCapturePath::PipeWireDmaBuf;
    }
    uint32_t consecutiveStrikes() const noexcept { return strikes_; }
    uint32_t demotions() const noexcept { return demotions_; }

    // Resets consecutive failure count on a successful import/capture frame.
    void recordSuccess() noexcept;

    // Records a DMA-BUF import or capture-path failure. Returns true when the
    // strike budget (3) was hit and the ladder demoted to a lower path.
    bool recordFailure() noexcept;

  private:
    LinuxCapturePath bestPathAtOrBelow(LinuxCapturePath floor) const noexcept;

    LinuxZeroCopyCapabilities caps_{};
    LinuxCapturePath current_ = LinuxCapturePath::None;
    uint32_t strikes_ = 0U;
    uint32_t demotions_ = 0U;
};

} // namespace satellite::screen
