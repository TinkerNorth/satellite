// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux system audio capture (ISoundPort) via runtime-loaded PipeWire
// (libpipewire-0.3.so.0, PW_KEY_STREAM_CAPTURE_SINK="true", 48 kHz stereo float,
// 240-frame quantum) with PulseAudio (libpulse.so.0, @DEFAULT_MONITOR@) fallback.
// Zero hard link-time dependencies.
#pragma once

#include "core/screen/linux_picture_policy.h"
#include "core/screen/sound_port.h"
#include "platform/linux/screen/linux_virtual_audio.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace satellite::screen::linuxos {

class LinuxSoundPort final : public ISoundPort {
  public:
    LinuxSoundPort();
    ~LinuxSoundPort() override;
    LinuxSoundPort(const LinuxSoundPort&) = delete;
    LinuxSoundPort& operator=(const LinuxSoundPort&) = delete;

    SoundSupport support() override;
    SoundStartResult start(ISoundSink& sink) override;
    SoundStartResult start(const SoundStart& what, ISoundSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> changed) override;

  private:
    LinuxSoundProbe probeBackends() const;
    bool startPipeWire(ISoundSink& sink, const std::string& targetSinkName, std::string& errDetail,
                       int64_t& errCode);
    bool startPulseAudio(ISoundSink& sink, std::string& errDetail, int64_t& errCode);
    void startWatcher();
    void stopWatcher();
    void signalChanged();

    std::mutex cbMtx_;
    std::function<void()> changed_;
    LinuxVirtualAudioSink virtualSink_;
    std::atomic<SoundStrategy> activeStrategy_{SoundStrategy::LoopbackShared};

    struct Impl;
    std::unique_ptr<Impl> impl_;
    struct WatchImpl;
    std::unique_ptr<WatchImpl> watcher_;
};

} // namespace satellite::screen::linuxos
