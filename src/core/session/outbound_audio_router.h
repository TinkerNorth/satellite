// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-free, zero-steady-state-allocation outbound controller audio (speaker &
// haptic) router for SessionService (`ThreadRole::AudioWorker`).
// Opus encoders are pre-staged on cold Topology plug/update so AudioWorker never
// allocates on the hot path.
#pragma once

#include "core/hot_table.h"
#include "core/mic_worker.h"
#include "core/ports.h"
#include "core/session/backend_feedback_router.h"
#include "core/session/hot_endpoint.h"
#include "core/types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace satellite::session {

enum class OutboundAudioLane : uint8_t { Speaker, Haptic };

class OutboundAudioRouter {
  public:
    OutboundAudioRouter(HotTable& hot, RxEpoch& rx, IClientPort& client, MicWorker& mic,
                        IAudioCodecFactory* audioCodecs,
                        BackendFeedbackRouter& feedback) noexcept
        : hot_(hot), rx_(rx), client_(client), mic_(mic), audioCodecs_(audioCodecs),
          feedback_(feedback) {}
    ~OutboundAudioRouter() { clearAllStagedCodecs(); }
    OutboundAudioRouter(const OutboundAudioRouter&) = delete;
    OutboundAudioRouter& operator=(const OutboundAudioRouter&) = delete;

    // Cold Topology codec pre-staging (off AudioWorker).
    void stageCodecsForSerial(uint32_t serial, bool mic, bool speaker, bool haptic);
    void clearStagedCodecsForSerial(uint32_t serial) noexcept;
    void clearAllStagedCodecs() noexcept;

    // Hot-path AudioWorker entry points (0 locks, 0 steady-state allocs).
    bool handleSpeakerAudio(uint32_t serial, const int16_t* stereo48k, size_t frames,
                            bool policyAllowed);
    bool handleHapticAudio(uint32_t serial, const int16_t* stereo48k, size_t frames,
                           bool policyAllowed);

    void bumpMicDropped() noexcept { counters_.micDropped.fetch_add(1, std::memory_order_relaxed); }

    AudioStreamCounts counts() const noexcept;

#ifdef SATELLITE_BUILD_TESTS
    void setLaneSeqForTest(OutboundAudioLane lane, uint32_t serial, uint32_t gen,
                           uint16_t seq) noexcept;
#endif

  private:
    static constexpr size_t AUDIO_LANE_FRAME_SAMPLES =
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS;

    struct AudioLane {
        uint32_t gen = 0;
        std::unique_ptr<IAudioEncoder> encoder;
        std::array<int16_t, AUDIO_LANE_FRAME_SAMPLES> pending{};
        size_t pendingCount = 0;
        uint16_t seq = 0;
    };

    struct AudioCounters {
        std::atomic<uint64_t> micDropped{0};
        std::atomic<uint64_t> speakerSent{0};
        std::atomic<uint64_t> speakerSilenceSuppressed{0};
        std::atomic<uint64_t> speakerEncodeFailed{0};
        std::atomic<uint64_t> hapticSent{0};
        std::atomic<uint64_t> hapticSilenceSuppressed{0};
        std::atomic<uint64_t> hapticEncodeFailed{0};
        std::atomic<uint64_t> hapticReducedToRumble{0};
    };

    static void bump(std::atomic<uint64_t>& c) noexcept {
        c.fetch_add(1, std::memory_order_relaxed);
    }

    AudioLane& audioLane(OutboundAudioLane lane, uint32_t serial, uint32_t gen);
    bool encodeAndSend(OutboundAudioLane lane, uint32_t serial, const AudioTarget& target,
                       const int16_t* stereo48k, size_t frames);
    void sendWindow(OutboundAudioLane lane, uint32_t serial, AudioLane& state,
                    const int16_t* frame);
    void reduceHapticWindow(uint32_t serial, uint32_t gen, const int16_t* frame);

    HotTable& hot_;
    RxEpoch& rx_;
    IClientPort& client_;
    MicWorker& mic_;
    IAudioCodecFactory* audioCodecs_ = nullptr;
    BackendFeedbackRouter& feedback_;

    AudioCounters counters_;
    std::array<AudioLane, MAX_BACKEND_CONTROLLERS + 1> speakerLanes_{};
    std::array<AudioLane, MAX_BACKEND_CONTROLLERS + 1> hapticLanes_{};
    std::array<std::atomic<IAudioEncoder*>, MAX_BACKEND_CONTROLLERS + 1> stagedSpeakerEnc_{};
    std::array<std::atomic<IAudioEncoder*>, MAX_BACKEND_CONTROLLERS + 1> stagedHapticEnc_{};
};

} // namespace satellite::session
