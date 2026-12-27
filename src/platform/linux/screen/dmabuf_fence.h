// SPDX-License-Identifier: LGPL-3.0-or-later

// Explicit (drm_syncobj / sync_file) and implicit (DMA_BUF_IOCTL_EXPORT_SYNC_FILE
// + poll / DMA_BUF_IOCTL_SYNC fallback) DMA-BUF fence synchronization before GPU
// video encoder import. Uses stable Linux kernel ioctl ABI definitions so builds
// work across all distros without requiring bleeding-edge kernel UAPI headers.
#pragma once

#include "core/screen/linux_zerocopy_ladder.h"

#include <cstdint>

namespace satellite::screen::linuxos {

inline constexpr int DMABUF_FENCE_DEFAULT_TIMEOUT_MS = 100;

struct DmaBufFenceWaitResult {
    bool ok = false;
    DmaBufFenceMode modeUsed = DmaBufFenceMode::None;
    bool timedOut = false;
    int errNo = 0;
};

// Waits on a Linux sync_file file descriptor via poll() until signaled.
DmaBufFenceWaitResult waitSyncFileFd(int syncFileFd,
                                     int timeoutMs = DMABUF_FENCE_DEFAULT_TIMEOUT_MS) noexcept;

// Waits on an explicit DRM timeline syncobj handle/point via
// DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT.
DmaBufFenceWaitResult waitExplicitSyncObj(int drmFd, uint32_t syncobjHandle, uint64_t point,
                                          int timeoutMs = DMABUF_FENCE_DEFAULT_TIMEOUT_MS) noexcept;

// Exports an implicit read sync_file from `dmaBufFd` (DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
// and waits via poll(). Falls back to DMA_BUF_IOCTL_SYNC START/END when running on
// kernels predating 5.20 (ENOTTY/EINVAL).
DmaBufFenceWaitResult
waitImplicitDmaBufReadFence(int dmaBufFd, int timeoutMs = DMABUF_FENCE_DEFAULT_TIMEOUT_MS) noexcept;

// Synchronizes `dmaBufFd` for GPU/CPU read using explicit sync_file or drm_syncobj
// first, falling back cleanly to implicit DMA-BUF fence export.
DmaBufFenceWaitResult
synchronizeDmaBufForRead(int dmaBufFd, int explicitSyncFd = -1, int drmFd = -1,
                         uint32_t syncobjHandle = 0U, uint64_t timelinePoint = 0ULL,
                         int timeoutMs = DMABUF_FENCE_DEFAULT_TIMEOUT_MS) noexcept;

// RAII bracket issuing DMA_BUF_IOCTL_SYNC(START|READ) and END|READ for CPU mmap.
class ScopedDmaBufCpuRead {
  public:
    explicit ScopedDmaBufCpuRead(int dmaBufFd) noexcept;
    ~ScopedDmaBufCpuRead();
    ScopedDmaBufCpuRead(const ScopedDmaBufCpuRead&) = delete;
    ScopedDmaBufCpuRead& operator=(const ScopedDmaBufCpuRead&) = delete;

    bool ok() const noexcept { return active_; }

  private:
    int fd_ = -1;
    bool active_ = false;
};

} // namespace satellite::screen::linuxos
