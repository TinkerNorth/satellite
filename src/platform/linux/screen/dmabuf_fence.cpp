// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/dmabuf_fence.h"

#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <ctime>

namespace satellite::screen::linuxos {

namespace {

// Stable Linux kernel UAPI structures (<linux/dma-buf.h> & <drm/drm.h>).
constexpr uint64_t DMABUF_SYNC_READ = 1ULL << 0U;
constexpr uint64_t DMABUF_SYNC_START = 0ULL << 2U;
constexpr uint64_t DMABUF_SYNC_END = 1ULL << 2U;

struct DmaBufSyncArgs {
    uint64_t flags = 0ULL;
};

struct DmaBufExportSyncFileArgs {
    uint32_t flags = 0U;
    int32_t fd = -1;
};

struct DrmSyncobjTimelineWaitArgs {
    uint64_t handles = 0ULL;
    uint64_t points = 0ULL;
    int64_t timeoutNsec = 0;
    uint32_t countHandles = 0U;
    uint32_t flags = 0U;
    uint32_t firstSignaled = 0U;
    uint32_t pad = 0U;
};

constexpr unsigned long IOCTL_DMABUF_SYNC = _IOW('b', 0, DmaBufSyncArgs);
constexpr unsigned long IOCTL_DMABUF_EXPORT_SYNC_FILE = _IOWR('b', 2, DmaBufExportSyncFileArgs);
constexpr unsigned long IOCTL_DRM_SYNCOBJ_TIMELINE_WAIT =
    _IOWR('d', 0xCA, DrmSyncobjTimelineWaitArgs);
constexpr uint32_t DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL = 1U << 0U;
constexpr uint32_t DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT = 1U << 1U;

int ioctlRetry(int fd, unsigned long req, void* arg) noexcept {
    int rc = -1;
    do { rc = ::ioctl(fd, req, arg); } while (rc < 0 && errno == EINTR);
    return rc;
}

int64_t monotonicNowNs() noexcept {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

} // namespace

DmaBufFenceWaitResult waitSyncFileFd(int syncFileFd, int timeoutMs) noexcept {
    DmaBufFenceWaitResult out;
    out.modeUsed = DmaBufFenceMode::ImplicitSyncFile;
    if (syncFileFd < 0) {
        out.errNo = EBADF;
        return out;
    }

    const int clampedMs = timeoutMs < 0 ? 0 : timeoutMs;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(clampedMs);

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        const int64_t remainMs =
            now < deadline
                ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
                : 0;

        struct pollfd pfd{};
        pfd.fd = syncFileFd;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, static_cast<int>(remainMs));
        if (rc > 0) {
            const auto revents = static_cast<unsigned>(static_cast<uint16_t>(pfd.revents));
            const unsigned errMask =
                static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLNVAL);
            if ((revents & errMask) != 0U) {
                out.errNo = EIO;
                return out;
            }
            out.ok = true;
            return out;
        }
        if (rc == 0) {
            out.timedOut = true;
            out.errNo = ETIMEDOUT;
            return out;
        }
        if (errno != EINTR) {
            out.errNo = errno;
            return out;
        }
    }
}

DmaBufFenceWaitResult waitExplicitSyncObj(int drmFd, uint32_t syncobjHandle, uint64_t point,
                                          int timeoutMs) noexcept {
    DmaBufFenceWaitResult out;
    out.modeUsed = DmaBufFenceMode::ExplicitDrmSyncObj;
    if (drmFd < 0 || syncobjHandle == 0U) {
        out.errNo = EINVAL;
        return out;
    }

    const int64_t clampedNs = static_cast<int64_t>(timeoutMs < 0 ? 0 : timeoutMs) * 1'000'000LL;
    DrmSyncobjTimelineWaitArgs args{};
    args.handles = reinterpret_cast<uintptr_t>(&syncobjHandle);
    args.points = reinterpret_cast<uintptr_t>(&point);
    args.timeoutNsec = monotonicNowNs() + clampedNs;
    args.countHandles = 1U;
    args.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;

    if (ioctlRetry(drmFd, IOCTL_DRM_SYNCOBJ_TIMELINE_WAIT, &args) == 0) {
        out.ok = true;
        return out;
    }
    out.errNo = errno;
    out.timedOut = (out.errNo == ETIME || out.errNo == ETIMEDOUT);
    return out;
}

DmaBufFenceWaitResult waitImplicitDmaBufReadFence(int dmaBufFd, int timeoutMs) noexcept {
    DmaBufFenceWaitResult out;
    out.modeUsed = DmaBufFenceMode::ImplicitSyncFile;
    if (dmaBufFd < 0) {
        out.errNo = EBADF;
        return out;
    }

    DmaBufExportSyncFileArgs exp{};
    exp.flags = static_cast<uint32_t>(DMABUF_SYNC_READ);
    exp.fd = -1;

    if (ioctlRetry(dmaBufFd, IOCTL_DMABUF_EXPORT_SYNC_FILE, &exp) == 0 && exp.fd >= 0) {
        out = waitSyncFileFd(exp.fd, timeoutMs);
        out.modeUsed = DmaBufFenceMode::ImplicitSyncFile;
        static_cast<void>(::close(exp.fd));
        return out;
    }

    const int expErr = errno;
    if (expErr == ENOTTY || expErr == EINVAL || expErr == EOPNOTSUPP) {
        // Fallback for Linux kernels < 5.20 without DMA_BUF_IOCTL_EXPORT_SYNC_FILE:
        // issue a synchronous DMA_BUF_IOCTL_SYNC read fence bracket.
        DmaBufSyncArgs startSync{DMABUF_SYNC_START | DMABUF_SYNC_READ};
        DmaBufSyncArgs endSync{DMABUF_SYNC_END | DMABUF_SYNC_READ};
        if (ioctlRetry(dmaBufFd, IOCTL_DMABUF_SYNC, &startSync) == 0) {
            static_cast<void>(ioctlRetry(dmaBufFd, IOCTL_DMABUF_SYNC, &endSync));
            out.ok = true;
            return out;
        }
        out.errNo = errno;
        return out;
    }

    out.errNo = expErr;
    return out;
}

DmaBufFenceWaitResult synchronizeDmaBufForRead(int dmaBufFd, int explicitSyncFd, int drmFd,
                                               uint32_t syncobjHandle, uint64_t timelinePoint,
                                               int timeoutMs) noexcept {
    if (explicitSyncFd >= 0) {
        DmaBufFenceWaitResult res = waitSyncFileFd(explicitSyncFd, timeoutMs);
        res.modeUsed = DmaBufFenceMode::ExplicitDrmSyncObj;
        return res;
    }
    if (drmFd >= 0 && syncobjHandle != 0U) {
        return waitExplicitSyncObj(drmFd, syncobjHandle, timelinePoint, timeoutMs);
    }
    return waitImplicitDmaBufReadFence(dmaBufFd, timeoutMs);
}

ScopedDmaBufCpuRead::ScopedDmaBufCpuRead(int dmaBufFd) noexcept : fd_(dmaBufFd) {
    if (fd_ < 0) return;
    DmaBufSyncArgs startSync{DMABUF_SYNC_START | DMABUF_SYNC_READ};
    active_ = (ioctlRetry(fd_, IOCTL_DMABUF_SYNC, &startSync) == 0);
}

ScopedDmaBufCpuRead::~ScopedDmaBufCpuRead() {
    if (!active_ || fd_ < 0) return;
    DmaBufSyncArgs endSync{DMABUF_SYNC_END | DMABUF_SYNC_READ};
    static_cast<void>(ioctlRetry(fd_, IOCTL_DMABUF_SYNC, &endSync));
}

} // namespace satellite::screen::linuxos
