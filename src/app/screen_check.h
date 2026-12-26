// SPDX-License-Identifier: LGPL-3.0-or-later

// What the operator's check asks of the screen and the sound, and what it found.
#pragma once

#include "core/screen/check_step.h"
#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"
#include "core/screen/stream_params.h"
#include "net/timed_wake.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace satellite::screen {

struct ScreenCheck {
    // The first that failed, and why: one of the codes the dashboard has words for.
    CheckStep failedStep = CheckStep::None;
    const char* reason = "";
    std::string detail; // the platform's words
    int64_t code = 0;   // and its number
    // What the steps that worked gave.
    std::optional<HostScreen> captured;
    std::string encoder;
    bool softwareEncoder = false;
    std::optional<VideoCodec> codec;
    uint32_t frames = 0;
    std::optional<uint32_t> meanEncodeUs;
    bool heard = false;         // 48 kHz and stereo, as every source gives it
    size_t sendBufferBytes = 0; // 0 while the lane is down

    bool ok() const noexcept { return failedStep == CheckStep::None; }
    void fail(CheckStep step, const char* why, std::string words = {}, int64_t number = 0) {
        if (!ok()) return;
        failedStep = step;
        reason = why;
        detail = std::move(words);
        code = number;
    }
};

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
