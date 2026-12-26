// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS system audio capture via CoreAudio Process Tap (macOS 14.2+),
// excluding Satellite's own process so sound-only streaming works without an
// active ScreenCaptureKit video stream.
#pragma once

#include "core/screen/sound_port.h"

#include <functional>
#include <memory>

namespace satellite::screen {

class MacSoundPort final : public ISoundPort {
  public:
    MacSoundPort();
    ~MacSoundPort() override;
    MacSoundPort(const MacSoundPort&) = delete;
    MacSoundPort& operator=(const MacSoundPort&) = delete;

    SoundSupport support() override;
    SoundStartResult start(ISoundSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace satellite::screen
