// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/synthetic_sound.h"

#include <array>
#include <cmath>
#include <numbers>

namespace satellite::screen {

namespace {

constexpr double TONE_HZ = 440.0;
constexpr double LEVEL = 0.25;

} // namespace

SoundStartResult SyntheticSound::start(ISoundSink& sink) {
    stop();
    stopping_.store(false, std::memory_order_seq_cst);
    thread_ = std::thread([this, &sink] { run(sink); });
    return {true, SoundReason::None, {}, 0};
}

void SyntheticSound::stop() {
    if (!thread_.joinable()) return;
    stopping_.store(true, std::memory_order_seq_cst);
    thread_.join();
}

void SyntheticSound::run(ISoundSink& sink) noexcept {
    constexpr auto BLOCK = std::chrono::microseconds(AUDIO_FRAME_US);
    constexpr double STEP = 2.0 * std::numbers::pi * TONE_HZ / AUDIO_SAMPLE_RATE;
    std::array<float, PC_SOUND_BLOCK_SAMPLES> block{};
    auto startsAt = std::chrono::steady_clock::now();
    double phase = 0.0;
    while (!stopping_.load(std::memory_order_seq_cst)) {
        const bool silent = silent_.load(std::memory_order_seq_cst);
        for (size_t i = 0; i < PC_SOUND_BLOCK_FRAMES; i++) {
            const auto sample = silent ? 0.0F : static_cast<float>(LEVEL * std::sin(phase));
            phase = std::fmod(phase + STEP, 2.0 * std::numbers::pi);
            block[2 * i] = sample;
            block[2 * i + 1] = sample;
        }
        std::this_thread::sleep_until(startsAt + BLOCK);
        sink.onSound(block, startsAt);
        startsAt += BLOCK;
    }
}

} // namespace satellite::screen
