// SPDX-License-Identifier: LGPL-3.0-or-later

// ScreenWorker-owned picture & virtual display pipeline supervisor.
// Enforces structural SAT-P0-2 ordering (RestorePhysicalMonitors strictly before
// ReleaseVirtualDisplay), zero-copy EncodePipelinePool convergence (including
// Cast + Native coexistence per WEB-CAST-01), RES-7 reconfigure() rollback, and
// LIVE-SAT-2 activeStrategy propagation.
#pragma once

#include "app/screen_worker_context.h"

#include <cstdint>
#include <map>

namespace satellite::screen {

class ScreenService;

class PicturePipelineSupervisor {
  public:
    PicturePipelineSupervisor() = default;
    PicturePipelineSupervisor(const PicturePipelineSupervisor&) = delete;
    PicturePipelineSupervisor& operator=(const PicturePipelineSupervisor&) = delete;

    void convergeRestoreDisplays(ScreenService& svc);
    void convergeVirtualAcquires(ScreenService& svc);
    void convergeVirtualReleases(ScreenService& svc);
    void convergePicture(ScreenService& svc);
    void detachPicture(ScreenService& svc);
    void detachMultiPictures(ScreenService& svc);
    void detachMultiStream(ScreenService& svc, uint32_t streamId);
    void watchPicture(ScreenService& svc);
    void convergeKeepAwake(ScreenService& svc);

    const AttachedPicture& singlePicture() const noexcept { return picture_; }
    const std::map<uint32_t, AttachedMultiPicture>& multiPictures() const noexcept {
        return multiPictures_;
    }
    bool hasStream(uint32_t streamId) const noexcept {
        return picture_.stream == streamId || multiPictures_.contains(streamId);
    }
    bool isActive() const noexcept { return picture_.stream != 0U || !multiPictures_.empty(); }

  private:
    void clearOrRebindMultiCursor(ScreenService& svc, uint32_t departingStreamId);

    std::map<uint32_t, AttachedMultiPicture> multiPictures_;
    AttachedPicture picture_{};
    uint32_t cursorTargetStream_ = 0U;
    bool heldAwake_ = false;
};

} // namespace satellite::screen
