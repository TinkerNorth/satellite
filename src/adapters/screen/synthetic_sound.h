// SPDX-License-Identifier: LGPL-3.0-or-later

// The PC's sound with no sound device: a tone, in blocks as a real one delivers
// them. For tests and for a development build with SATELLITE_SCREEN_SOURCE=synthetic.
#pragma once

#include "core/screen/sound_port.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace satellite::screen {

class SyntheticSound final : public ISoundPort {
  public:
    SyntheticSound() = default;
    ~SyntheticSound() override { SyntheticSound::stop(); }
    SyntheticSound(const SyntheticSound&) = delete;
    SyntheticSound& operator=(const SyntheticSound&) = delete;

    SoundSupport support() override { return {SoundReason::None, {}, 0, "synthetic"}; }
    SoundStartResult start(ISoundSink& sink) override;
    void stop() override;
    void setChangeCallback(std::function<void()> /*changed*/) override {} // it never does

    void setSilent(bool silent) noexcept { silent_.store(silent, std::memory_order_seq_cst); }

  private:
    void run(ISoundSink& sink) noexcept;

    std::atomic<bool> stopping_{false};
    std::atomic<bool> silent_{false};
    std::thread thread_;
};

} // namespace satellite::screen
