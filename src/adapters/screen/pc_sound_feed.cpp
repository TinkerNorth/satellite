// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/pc_sound_feed.h"

#include <algorithm>

namespace satellite::screen {

void PcSoundFeed::onSound(PcSoundBlock block,
                          std::chrono::steady_clock::time_point capturedAt) noexcept {
    // Exact zeros are a PC that plays nothing. Anything else is sound, however
    // quiet: a threshold would cut the end off every fade.
    const bool silent = std::all_of(block.begin(), block.end(), [](float s) { return s == 0.0F; });
    silentBlocks_ = silent ? std::min(silentBlocks_ + 1, TAIL_BLOCKS + 1) : 0;
    if (silentBlocks_ > TAIL_BLOCKS) {
        bufferedBlocks_ = 0;
        return;
    }

    if (blocksPerPacket_ == 1) {
        SoundPacket* packet = ring_.claim();
        if (packet == nullptr) return; // a third of a second behind: this block is lost
        const size_t bytes = encoder_.encode(block, packet->bytes);
        if (bytes == 0) return;
        packet->size = static_cast<uint16_t>(bytes);
        packet->capturedAt = capturedAt;
        ring_.publish();
        if (sender_.wake != nullptr) sender_.wake(sender_.target);
        return;
    }

    if (bufferedBlocks_ == 0) firstCapturedAt_ = capturedAt;
    std::copy(block.begin(), block.end(),
              accumulated_.begin() +
                  static_cast<std::ptrdiff_t>(bufferedBlocks_ * STEREO_SAMPLES_PER_BLOCK));
    bufferedBlocks_++;
    if (bufferedBlocks_ < blocksPerPacket_) return;

    const size_t totalFrames = static_cast<size_t>(bufferedBlocks_) * PC_SOUND_BLOCK_FRAMES;
    bufferedBlocks_ = 0;

    SoundPacket* packet = ring_.claim();
    if (packet == nullptr) return;
    const size_t bytes = encoder_.encodeFrames(
        std::span<const float>(accumulated_.data(), totalFrames * 2), totalFrames, packet->bytes);
    if (bytes == 0) return;
    packet->size = static_cast<uint16_t>(bytes);
    packet->capturedAt = firstCapturedAt_;
    ring_.publish();
    if (sender_.wake != nullptr) sender_.wake(sender_.target);
}

void PcSoundFeed::onSoundFailed(int64_t code) noexcept {
    failedCode_.store(code, std::memory_order_relaxed);
    failed_.store(true, std::memory_order_release);
}

std::optional<int64_t> PcSoundFeed::failure() const noexcept {
    if (!failed_.load(std::memory_order_acquire)) return std::nullopt;
    return failedCode_.load(std::memory_order_relaxed);
}

} // namespace satellite::screen
