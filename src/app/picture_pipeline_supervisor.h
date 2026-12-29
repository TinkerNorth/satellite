// SPDX-License-Identifier: LGPL-3.0-or-later

// ScreenWorker-owned picture & virtual display pipeline supervisor.
// Enforces structural SAT-P0-2 ordering (RestorePhysicalMonitors strictly before
// ReleaseVirtualDisplay), unified zero-copy EncodePipelinePool convergence for
// native, Cast, and GameStream streams (with DisplayStrategy::Auto VDD acquire
// & fallback, RES-7 in-place reconfigure() rollback, and off-hot-thread Layer 1-4
// physical blanking), plus thin legacy IPicturePort fallback when !hasEncodePool.
#pragma once

#include "app/screen_worker_context.h"

#include <cstdint>
#include <map>
#include <string>

namespace satellite::screen {

class IPictureSupervisorHost;
struct PictureConvergenceSnapshot;
struct WantedVideoRuntime;

class PicturePipelineSupervisor {
  public:
    PicturePipelineSupervisor() = default;
    explicit PicturePipelineSupervisor(std::chrono::milliseconds pictureOwedFor) noexcept
        : pictureOwedFor_(pictureOwedFor) {}
    PicturePipelineSupervisor(const PicturePipelineSupervisor&) = delete;
    PicturePipelineSupervisor& operator=(const PicturePipelineSupervisor&) = delete;

    void convergeRestoreDisplays(IPictureSupervisorHost& host);
    void convergeVirtualAcquires(IPictureSupervisorHost& host);
    void convergeVirtualReleases(IPictureSupervisorHost& host);
    void convergePicture(IPictureSupervisorHost& host);
    void detachPicture(IPictureSupervisorHost& host);
    void detachMultiPictures(IPictureSupervisorHost& host);
    void detachMultiStream(IPictureSupervisorHost& host, uint32_t streamId);
    void watchPicture(IPictureSupervisorHost& host);
    void convergeKeepAwake(IPictureSupervisorHost& host);

    const AttachedPicture& singlePicture() const noexcept { return picture_; }
    const std::map<uint32_t, AttachedMultiPicture>& multiPictures() const noexcept {
        return multiPictures_;
    }
    bool hasStream(uint32_t streamId) const noexcept {
        return picture_.stream == streamId || multiPictures_.contains(streamId);
    }
    bool isActive() const noexcept { return picture_.stream != 0U || !multiPictures_.empty(); }

  private:
    struct AutoVirtualLease {
        VirtualDisplayHandle handle = INVALID_VIRTUAL_DISPLAY_HANDLE;
        std::string osDisplayId;
        uint32_t refCount = 0U;
    };

    void convergePoolPictures(IPictureSupervisorHost& host, const PictureConvergenceSnapshot& snap);
    void convergeLegacySinglePicture(IPictureSupervisorHost& host,
                                     const PictureConvergenceSnapshot& snap);
    void clearOrRebindMultiCursor(IPictureSupervisorHost& host, uint32_t departingStreamId);
    bool acquireOrReuseAutoVirtual(IPictureSupervisorHost& host,
                                   const PictureConvergenceSnapshot& snap,
                                   const WantedVideoRuntime& w, const std::string& autoVirtualKey,
                                   VirtualDisplayHandle& outHandle, std::string& outOsDisplayId);
    void releaseAutoVirtualRef(IPictureSupervisorHost& host, const std::string& autoVirtualKey);

    std::map<uint32_t, AttachedMultiPicture> multiPictures_;
    std::map<std::string, AutoVirtualLease> autoVirtualLeases_;
    AttachedPicture picture_{};
    uint32_t cursorTargetStream_ = 0U;
    bool heldAwake_ = false;
    std::chrono::milliseconds pictureOwedFor_{1000};
};

} // namespace satellite::screen
