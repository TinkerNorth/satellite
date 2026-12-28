// SPDX-License-Identifier: LGPL-3.0-or-later

// Multi-stream lock-free audio capture & fan-out hub.
// Control plane runs exclusively on ThreadRole::ScreenWorker (0 TrackedMutexes!).
// Hot audio capture thread (ThreadRole::AudioWorker) fans out real 2.0 / 5.1 / 7.1
// RFC 7845 PCM blocks to up to MAX_ACTIVE_STREAMS subscribers (native SoundRing,
// Cast SoundRing, or external GameStream sound sinks) with zero locks and zero
// heap allocations, performing ITU-R BS.775-3 downmix in pre-allocated scratch
// whenever a 2ch/1ch subscriber shares a 5.1/7.1 capture source.
#pragma once

#include "adapters/screen/pc_sound_encoder.h"
#include "core/role_owned.h"
#include "core/screen/picture_link.h"
#include "core/screen/sound_port.h"
#include "core/screen/stream_registry.h"
#include "net/screen_lane.h"
#include "net/screen_lanes.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace satellite::screen {

// Pure ITU-R BS.775-3 downmix from RFC 7845 Vorbis 5.1 / 7.1 to interleaved stereo
// float32 (zero allocations; exported for unit testing).
void downmixVorbisToStereo(const float* inInterleaved, uint8_t inChannels, size_t frames,
                           float* outStereo) noexcept;

// One subscriber attached to AudioCaptureHub (either an Opus-encoded SoundRing
// lane or a raw PCM ISoundSink such as GameStream).
class AudioHubSubscriber {
  public:
    // Ring-backed subscriber (native Dish 5 ms or Cast 10/20/40/60 ms Opus):
    AudioHubSubscriber(uint32_t streamId, PcSoundEncoder encoder, SoundRing& ring,
                       PictureLink::Wake wake, uint32_t ptimeMs, uint8_t negotiatedChannels);

    // Raw PCM passthrough subscriber (e.g. GameStream ExternalSoundSink):
    AudioHubSubscriber(uint32_t streamId, ISoundSink& rawSink, uint8_t negotiatedChannels);

    uint32_t streamId() const noexcept { return streamId_; }
    uint8_t channels() const noexcept { return channels_; }

    void deliver(const PcAudioBlock& block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept;
    void notifyFailed(int64_t code) noexcept;

  private:
    static constexpr uint32_t MAX_BLOCKS_PER_PACKET = 12U;
    static constexpr uint32_t TAIL_BLOCKS = 4U;

    uint32_t streamId_ = 0U;
    uint8_t channels_ = 2U;
    uint32_t blocksPerPacket_ = 1U;
    std::optional<PcSoundEncoder> encoder_;
    SoundRing* ring_ = nullptr;
    PictureLink::Wake wake_{};
    ISoundSink* rawSink_ = nullptr;

    std::array<float, PC_SOUND_BLOCK_FRAMES * PC_SOUND_CHANNELS> stereoScratch_{};
    std::array<float, MAX_BLOCKS_PER_PACKET * PC_SOUND_BLOCK_FRAMES * PC_SOUND_MAX_CHANNELS>
        accumulated_{};
    uint32_t bufferedBlocks_ = 0U;
    std::chrono::steady_clock::time_point firstCapturedAt_{};
    uint32_t silentBlocks_ = TAIL_BLOCKS;
};

class AudioCaptureHub final : public ISoundSink {
  public:
    AudioCaptureHub() = default;
    ~AudioCaptureHub() override = default;
    AudioCaptureHub(const AudioCaptureHub&) = delete;
    AudioCaptureHub& operator=(const AudioCaptureHub&) = delete;

    // Control plane (ThreadRole::ScreenWorker only; zero TrackedMutexes):
    bool addSubscriber(std::unique_ptr<AudioHubSubscriber> sub);
    void removeSubscriber(uint32_t streamId) noexcept;
    void clearSubscribers() noexcept;

    // Lock-free query safe from any thread (fixes SAT-P0-4: ScreenService::checkSound()
    // checks this before touching ISoundPort::stop() while GameStream/multi-stream is live!).
    bool hasActiveSubscribers() const noexcept {
        return activeCount_.load(std::memory_order_acquire) > 0U;
    }
    uint32_t activeSubscriberCount() const noexcept {
        return activeCount_.load(std::memory_order_acquire);
    }
    std::optional<int64_t> lastFailure() const noexcept;
    void clearFailure() noexcept;

    // ISoundSink (hot path: ThreadRole::AudioWorker, zero locks / zero allocs):
    void onSound(PcSoundBlock block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept override;
    void onAudio(const PcAudioBlock& block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept override;
    void onSoundFailed(int64_t code) noexcept override;

  private:
    struct Slot {
        std::atomic<uint32_t> streamId{0};
        std::atomic<AudioHubSubscriber*> ptr{nullptr};
        std::unique_ptr<AudioHubSubscriber> owned;
    };

    void waitForAudioPass() const noexcept;

    std::array<Slot, MAX_ACTIVE_STREAMS> slots_{};
    PassCount audioPass_{};
    std::atomic<uint32_t> activeCount_{0};
    std::atomic<int64_t> failedCode_{0};
    std::atomic<bool> failed_{false};
};

} // namespace satellite::screen
