// SPDX-License-Identifier: LGPL-3.0-or-later

// External GameStream/Moonlight media attachment collaborator for ScreenService.
// Shares ScreenService's single `screen.state` mutex (zero new locks, zero new
// lock-order edges — preserves exact `gamestream.media_cfg -> screen.state` order
// and defers SessionService epoch notifications to ThreadRole::ScreenWorker).
#pragma once

#include "app/screen_worker_context.h"
#include "core/screen/external_media_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_domain.h"
#include "core/tracked_mutex.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace satellite::screen {

struct ActiveExternalMedia {
    ExternalMediaRequest req;
    IExternalMediaSink* sink = nullptr;
};

class ExternalMediaBridge {
  public:
    ExternalMediaBridge() = default;
    ExternalMediaBridge(const ExternalMediaBridge&) = delete;
    ExternalMediaBridge& operator=(const ExternalMediaBridge&) = delete;

    ExternalPictureSink& pictureSink() noexcept { return pictureSink_; }
    ExternalSoundSink& soundSink() noexcept { return soundSink_; }

    // ---- Lock-free hot/atomic controls ----
    void requestKeyframe(IPicturePort& orderPort) noexcept;
    void requestRepair(uint32_t refFrame, IPicturePort& orderPort) noexcept;
    void setTargetBitrateBps(uint64_t bps, IPicturePort& orderPort) noexcept;

    void requestStopFromDomain() noexcept { stopRequested_.store(true, std::memory_order_release); }
    bool takeStopRequested() noexcept {
        return stopRequested_.exchange(false, std::memory_order_acq_rel);
    }
    void markEpochMoved() noexcept { epochMoved_.store(true, std::memory_order_release); }
    bool takeEpochMoved() noexcept {
        return epochMoved_.exchange(false, std::memory_order_acq_rel);
    }

    // ---- Caller-locked (`screen.state`) state operations ----
    bool hasActiveLocked() const noexcept { return media_.has_value(); }
    const std::optional<ActiveExternalMedia>& mediaLocked() const noexcept { return media_; }
    uint64_t generationLocked() const noexcept { return gen_; }
    uint64_t pictureGenLocked() const noexcept { return pictureGen_; }

    DomainEffects startLocked(const ExternalMediaRequest& req, IExternalMediaSink* sink,
                              const std::string& physDisplayId, uint64_t nowUs,
                              ScreenDomain& domain);
    bool updateLocked(const ExternalMediaRequest& req, bool& outNeedsImmediateKeyframe);
    DomainEffects stopLocked(ScreenDomain& domain);

    bool tryActivatePictureLocked(uint64_t externalGen, bool inPlaceReconfigure,
                                  uint64_t bitrateBps, uint32_t fps, uint32_t maxFrameBytes);
    void onPictureDetachedLocked() noexcept;
    bool tryActivateAudioLocked(uint64_t externalGen, uint8_t channels);
    void onAudioDetachedLocked() noexcept;

    void setStopCallbackLocked(std::function<void()> cb) { stopCallback_ = std::move(cb); }
    std::function<void()> stopCallbackLocked() const { return stopCallback_; }

    void detachSinksOffLock() noexcept;
    void notifyDetached() noexcept { stopCv_.notify_all(); }
    void waitUntilDetached(TrackedMutex& mutex, std::chrono::milliseconds timeout);

  private:
    ExternalPictureSink pictureSink_;
    ExternalSoundSink soundSink_;
    std::optional<ActiveExternalMedia> media_;
    uint64_t gen_ = 0U;
    uint64_t pictureGen_ = 0U;
    uint64_t soundGen_ = 0U;
    bool pictureActive_ = false;
    bool soundActive_ = false;
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> epochMoved_{false};
    std::condition_variable_any stopCv_;
    std::function<void()> stopCallback_;
};

} // namespace satellite::screen
