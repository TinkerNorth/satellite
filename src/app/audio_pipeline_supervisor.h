// SPDX-License-Identifier: LGPL-3.0-or-later

// ScreenWorker-owned audio pipeline supervisor.
// Drives ISoundPort + AudioCaptureHub from ScreenDomain's ConvergencePlan without
// restarting capture when a viewer downgrades channels (7.1 -> 5.1 -> 2.0), honoring
// AudioRouteMode::Both (LoopbackShared) and discrete 5.1/7.1 GameStream audio (AUD-8).
#pragma once

#include "app/screen_worker_context.h"

#include <cstdint>
#include <map>

namespace satellite::screen {

class IAudioSupervisorHost;

class AudioPipelineSupervisor {
  public:
    AudioPipelineSupervisor() = default;
    AudioPipelineSupervisor(const AudioPipelineSupervisor&) = delete;
    AudioPipelineSupervisor& operator=(const AudioPipelineSupervisor&) = delete;

    void converge(IAudioSupervisorHost& host);
    void detach(IAudioSupervisorHost& host);
    void removeSubscriber(IAudioSupervisorHost& host, uint32_t streamId);
    void watch(IAudioSupervisorHost& host);

    bool portStarted() const noexcept { return audioPortStarted_; }
    uint32_t primaryStream() const noexcept { return soundStream_; }
    uint8_t capturedChannels() const noexcept { return capturedChannels_; }
    bool hasSubscriber(uint32_t streamId) const noexcept {
        return audioSubscribers_.contains(streamId);
    }

  private:
    std::map<uint32_t, ActiveAudioSub> audioSubscribers_;
    bool audioPortStarted_ = false;
    uint32_t soundStream_ = 0U;
    uint8_t soundChannels_ = 0U;
    uint8_t capturedChannels_ = 2U;
    uint32_t soundPtimeMs_ = 5U;
    SoundStrategy soundStrategyStarted_ = SoundStrategy::Auto;
    AudioSourceKind soundSourceStarted_ = AudioSourceKind::SystemDefault;
    uint32_t targetPidStarted_ = 0U;
};

} // namespace satellite::screen
