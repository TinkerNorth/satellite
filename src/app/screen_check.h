// SPDX-License-Identifier: LGPL-3.0-or-later

// What the operator's check asks of the screen and the sound, and what it found.
#pragma once

#include "core/screen/screen_api.h"
#include "core/screen/sound_port.h"
#include "core/sys/timed_wake.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>

namespace satellite::screen {

// Listens until the first block, or until the source says that it stopped.
class FirstSound final : public ISoundSink {
  public:
    explicit FirstSound(satellite::TimedWake& wake) : wake_(wake) {}

    void onSound(PcSoundBlock /*block*/,
                 std::chrono::steady_clock::time_point /*capturedAt*/) noexcept override {
        if (!heard_.exchange(true, std::memory_order_seq_cst)) wake_.notify();
    }
    void onSoundFailed(int64_t code) noexcept override {
        code_.store(code, std::memory_order_relaxed);
        failed_.store(true, std::memory_order_seq_cst);
        wake_.notify();
    }
    bool isOver() const noexcept { return heard_.load(std::memory_order_seq_cst) || failure(); }
    std::optional<int64_t> failure() const noexcept {
        if (!failed_.load(std::memory_order_seq_cst)) return std::nullopt;
        return code_.load(std::memory_order_relaxed);
    }

  private:
    satellite::TimedWake& wake_;
    std::atomic<bool> heard_{false};
    std::atomic<bool> failed_{false};
    std::atomic<int64_t> code_{0};
};

} // namespace satellite::screen
