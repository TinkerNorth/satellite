// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS system audio capture via CoreAudio Process Tap (macOS 14.2+),
// excluding Satellite's own process so sound-only streaming works without an
// active ScreenCaptureKit video stream.
#pragma once

#include "core/screen/mac_vdisplay_policy.h"
#include "core/screen/sound_port.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace satellite::screen {

enum class MacSoundSource : uint8_t {
    System,
    Pattern,
};

// Resolves macOS CoreAudio Process Tap mute behavior (`CATapMutedWhenTapped` vs
// `CATapUnmuted`) for `configured` on the current macOS version.
MacAudioStrategyDecision resolveMacSoundStrategy(SoundStrategy configured,
                                                 bool hasOutputDevice = true) noexcept;

class MacSoundPort final : public ISoundPort {
  public:
    explicit MacSoundPort(MacSoundSource source = MacSoundSource::System);
    ~MacSoundPort() override;
    MacSoundPort(const MacSoundPort&) = delete;
    MacSoundPort& operator=(const MacSoundPort&) = delete;

    SoundSupport support() override;
    SoundStartResult start(ISoundSink& sink) override;
    SoundStartResult start(const SoundStart& what, ISoundSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace satellite::screen
