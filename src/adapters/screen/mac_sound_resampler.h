// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure float32 downmixer, polyphase resampler adapter and 5 ms (240-frame)
// re-blocker for macOS system audio capture. Allocates only in configure().
#pragma once

#include "core/audio/polyphase_resampler.h"
#include "core/screen/sound_port.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace satellite::screen {

// Converts interleaved or planar float32 PCM of arbitrary sample rate and
// channel count into exact 48 kHz stereo float32 PcSoundBlocks (240 frames).
class MacSoundResampler {
  public:
    using Clock = std::chrono::steady_clock;

    // Configures input format and pre-allocates internal scratch space for up
    // to `maxInputFrames` per push so push*() performs zero heap allocations.
    bool configure(uint32_t inSampleRateHz, uint32_t inChannels, size_t maxInputFrames = 4096U);

    void reset() noexcept;

    uint32_t inSampleRateHz() const noexcept { return inSampleRateHz_; }
    uint32_t inChannels() const noexcept { return inChannels_; }
    bool identityRate() const noexcept { return resampler_.identity(); }
    bool usingInterpolatedPolyphase() const noexcept { return resampler_.interpolated(); }
    size_t tapsPerPhase() const noexcept { return resampler_.tapsPerPhase(); }

    // Allocation-free, lock-free stereo downmix helpers safe for real-time audio threads.
    static void downmixInterleavedToStereo(const float* in, uint32_t channels, size_t frames,
                                           float* outStereo) noexcept;
    static void downmixPlanarToStereo(const float* const* channels, uint32_t channelCount,
                                      size_t frameOffset, size_t frames, float* outStereo) noexcept;

    // Downmixes, resamples and emits every complete 5 ms PcSoundBlock through
    // `emit(PcSoundBlock, Clock::time_point)`. `firstSampleAt` is the capture
    // time of the first frame in `interleaved`.
    template <typename EmitFn>
    void pushInterleaved(const float* interleaved, size_t frames, Clock::time_point firstSampleAt,
                         EmitFn&& emit) noexcept(std::is_nothrow_invocable_v<EmitFn&, PcSoundBlock,
                                                                             Clock::time_point>) {
        if (interleaved == nullptr || frames == 0U || inChannels_ == 0U || stereoScratch_.empty()) {
            return;
        }
        size_t offset = 0U;
        while (offset < frames) {
            const size_t chunk = std::min(frames - offset, stereoScratch_.size() / 2U);
            downmixInterleavedToStereo(interleaved + offset * inChannels_, inChannels_, chunk,
                                       stereoScratch_.data());
            const auto chunkAt = firstSampleAt + durationOfInputFrames(offset);
            processStereo(stereoScratch_.data(), chunk, chunkAt, emit);
            offset += chunk;
        }
    }

    template <typename EmitFn>
    void pushPlanar(const float* const* channels, uint32_t channelCount, size_t frames,
                    Clock::time_point firstSampleAt,
                    EmitFn&& emit) noexcept(std::is_nothrow_invocable_v<EmitFn&, PcSoundBlock,
                                                                        Clock::time_point>) {
        if (channels == nullptr || channelCount == 0U || frames == 0U || stereoScratch_.empty()) {
            return;
        }
        size_t offset = 0U;
        while (offset < frames) {
            const size_t chunk = std::min(frames - offset, stereoScratch_.size() / 2U);
            downmixPlanarToStereo(channels, channelCount, offset, chunk, stereoScratch_.data());
            const auto chunkAt = firstSampleAt + durationOfInputFrames(offset);
            processStereo(stereoScratch_.data(), chunk, chunkAt, emit);
            offset += chunk;
        }
    }

  private:
    Clock::duration durationOfInputFrames(size_t frames) const noexcept;
    static float clampUnit(float value) noexcept {
        if (!std::isfinite(value)) return 0.0F;
        return std::clamp(value, -1.0F, 1.0F);
    }

    template <typename EmitFn>
    void processStereo(const float* stereo, size_t frames, Clock::time_point chunkAt,
                       EmitFn&& emit) noexcept(std::is_nothrow_invocable_v<EmitFn&, PcSoundBlock,
                                                                           Clock::time_point>) {
        if (identityRate()) {
            appendOutput(stereo, frames, chunkAt, emit);
            return;
        }
        const size_t capFrames = resampled_.size() / PC_SOUND_CHANNELS;
        const size_t produced =
            resampler_.process(stereo, frames, resampled_.data(), capFrames, false, true);
        if (produced > 0U) appendOutput(resampled_.data(), produced, chunkAt, emit);
    }

    template <typename EmitFn>
    void appendOutput(const float* stereo, size_t frames, Clock::time_point chunkAt,
                      EmitFn&& emit) noexcept(std::is_nothrow_invocable_v<EmitFn&, PcSoundBlock,
                                                                          Clock::time_point>) {
        size_t pos = 0U;
        while (pos < frames) {
            if (blockFrames_ == 0U) {
                const auto offsetNs =
                    static_cast<int64_t>((pos * 1'000'000'000ULL) / AUDIO_SAMPLE_RATE);
                blockStartAt_ = chunkAt + std::chrono::nanoseconds(offsetNs);
            }
            const size_t need = PC_SOUND_BLOCK_FRAMES - blockFrames_;
            const size_t take = std::min(need, frames - pos);
            const size_t dstOff = blockFrames_ * PC_SOUND_CHANNELS;
            const size_t srcOff = pos * PC_SOUND_CHANNELS;
            const size_t sampleCount = take * PC_SOUND_CHANNELS;
            for (size_t i = 0U; i < sampleCount; ++i) { block_[dstOff + i] = stereo[srcOff + i]; }
            blockFrames_ += take;
            pos += take;
            if (blockFrames_ == PC_SOUND_BLOCK_FRAMES) {
                emit(PcSoundBlock{block_}, blockStartAt_);
                blockFrames_ = 0U;
            }
        }
    }

    uint32_t inSampleRateHz_ = AUDIO_SAMPLE_RATE;
    uint32_t inChannels_ = PC_SOUND_CHANNELS;
    satellite::audio::PolyphaseResampler resampler_{};
    std::vector<float> stereoScratch_;
    std::vector<float> resampled_;

    std::array<float, PC_SOUND_BLOCK_SAMPLES> block_{};
    size_t blockFrames_ = 0U;
    Clock::time_point blockStartAt_{};
};

} // namespace satellite::screen
