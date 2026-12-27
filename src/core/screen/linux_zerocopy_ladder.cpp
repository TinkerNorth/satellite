// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/linux_zerocopy_ladder.h"

namespace satellite::screen {

const char* linuxCapturePathName(LinuxCapturePath path) noexcept {
    switch (path) {
    case LinuxCapturePath::None:
        return "none";
    case LinuxCapturePath::ExtImageCopyDmaBuf:
        return "ext-image-copy-dmabuf";
    case LinuxCapturePath::PipeWireDmaBuf:
        return "pipewire-dmabuf";
    case LinuxCapturePath::PipeWireMemFd:
        return "pipewire-memfd";
    case LinuxCapturePath::ShmCpu:
        return "shm-cpu";
    }
    return "none";
}

const char* dmaBufFenceModeName(DmaBufFenceMode mode) noexcept {
    switch (mode) {
    case DmaBufFenceMode::None:
        return "none";
    case DmaBufFenceMode::ExplicitDrmSyncObj:
        return "explicit-drm-syncobj";
    case DmaBufFenceMode::ImplicitSyncFile:
        return "implicit-sync-file";
    }
    return "none";
}

LinuxZeroCopyLadder::LinuxZeroCopyLadder(const LinuxZeroCopyCapabilities& caps) noexcept {
    reset(caps);
}

void LinuxZeroCopyLadder::reset(const LinuxZeroCopyCapabilities& caps) noexcept {
    caps_ = caps;
    strikes_ = 0U;
    demotions_ = 0U;
    current_ = bestPathAtOrBelow(LinuxCapturePath::ExtImageCopyDmaBuf);
}

LinuxCapturePath LinuxZeroCopyLadder::bestPathAtOrBelow(LinuxCapturePath floor) const noexcept {
    const bool dmaBufFenceUsable = caps_.hasExplicitSyncObj || caps_.hasImplicitSyncFile;
    const bool canDmaBuf = caps_.hasDmaBuf && caps_.encoderSupportsDmaBuf && dmaBufFenceUsable;

    if (floor <= LinuxCapturePath::ExtImageCopyDmaBuf && caps_.hasExtImageCopy && canDmaBuf) {
        return LinuxCapturePath::ExtImageCopyDmaBuf;
    }
    if (floor <= LinuxCapturePath::PipeWireDmaBuf && caps_.hasPipeWireDmaBuf && canDmaBuf) {
        return LinuxCapturePath::PipeWireDmaBuf;
    }
    if (floor <= LinuxCapturePath::PipeWireMemFd && caps_.hasPipeWireMemFd) {
        return LinuxCapturePath::PipeWireMemFd;
    }
    if (floor <= LinuxCapturePath::ShmCpu && caps_.hasShm) { return LinuxCapturePath::ShmCpu; }
    return LinuxCapturePath::None;
}

DmaBufFenceMode LinuxZeroCopyLadder::fenceMode() const noexcept {
    if (!isZeroCopy()) return DmaBufFenceMode::None;
    if (caps_.hasExplicitSyncObj) return DmaBufFenceMode::ExplicitDrmSyncObj;
    if (caps_.hasImplicitSyncFile) return DmaBufFenceMode::ImplicitSyncFile;
    return DmaBufFenceMode::None;
}

void LinuxZeroCopyLadder::recordSuccess() noexcept { strikes_ = 0U; }

bool LinuxZeroCopyLadder::recordFailure() noexcept {
    if (current_ == LinuxCapturePath::None || current_ == LinuxCapturePath::ShmCpu) return false;
    strikes_++;
    if (strikes_ < LINUX_ZEROCOPY_STRIKE_BUDGET) return false;

    const auto nextFloor = static_cast<LinuxCapturePath>(static_cast<uint8_t>(current_) + 1U);
    const LinuxCapturePath demoted = bestPathAtOrBelow(nextFloor);
    strikes_ = 0U;
    if (demoted == LinuxCapturePath::None || demoted == current_) return false;
    current_ = demoted;
    demotions_++;
    return true;
}

} // namespace satellite::screen
