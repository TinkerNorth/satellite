// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal shared helpers & hot-path sink types used by ScreenService and its
// RoleOwned<..., ThreadRole::ScreenWorker> supervisors. Zero locks, zero OS headers.
#pragma once

#include "core/cast/receiver_messages.h"
#include "core/cast/sctp_codec.h"
#include "core/platform_info.h"
#include "core/screen/apps_port.h"
#include "core/screen/audio_mix_matrix.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/external_media_port.h"
#include "core/screen/frame_schedule.h"
#include "core/screen/picture_link.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_crypto_port.h"
#include "core/screen/screen_domain_types.h"
#include "core/screen/sound_port.h"
#include "core/screen/sound_ring.h"
#include "core/screen/stream_params.h"
#include "core/screen/virtual_display_pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace satellite::screen {

class ScreenLane;

// Native stream IDs always carry the top two bits set (>= 0xC0000000), so 1 and 2
// uniquely identify attached Cast WebRTC and external GameStream pipelines without collision.
constexpr uint32_t CAST_ATTACHMENT_ID = 1U;
constexpr uint32_t GAMESTREAM_ATTACHMENT_ID = 2U;
constexpr uint32_t LOOPBACK_IPV4_NBO = 0x0100007FU;
// Cast JSON payload safety ceiling (35 KiB encoded data URL -> safely below Cast 64 KiB cap).
constexpr size_t CAST_LAUNCH_ART_DATA_URL_MAX_BYTES = 35'840U;

using ScreenClock = std::chrono::steady_clock;

inline SendLimits limitsFor(const VideoParams& video, uint8_t reportEveryFrames,
                            uint32_t maxReferenceDistance,
                            std::optional<uint32_t> maxBitrateKbpsOverride = std::nullopt,
                            PacingMode pacingMode = PacingMode::Balanced) {
    const PictureRates rates = pickRates(video);
    uint64_t initialUserCap = 0ULL;
    if (maxBitrateKbpsOverride && *maxBitrateKbpsOverride >= 5'000U &&
        *maxBitrateKbpsOverride <= 250'000U) {
        const uint64_t userCap = uint64_t{*maxBitrateKbpsOverride} * 1'000ULL;
        initialUserCap = std::clamp(userCap, rates.floorBps, uint64_t{250'000'000ULL});
    }
    SendLimits limits;
    limits.bitrate = {1'000'000U / std::max(video.fps, 1U), rates.startBps, rates.floorBps,
                      rates.capBps};
    limits.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
    limits.maxReferenceDistance = maxReferenceDistance;
    limits.wireless = reportEveryFrames > 1U;
    limits.initialUserCapBps = initialUserCap;
    limits.pacingMode = pacingMode;
    return limits;
}

inline uint64_t userCapBpsFor(std::optional<uint32_t> maxBitrateKbps) noexcept {
    if (!maxBitrateKbps || *maxBitrateKbps < 5'000U || *maxBitrateKbps > 250'000U) { return 0ULL; }
    return uint64_t{*maxBitrateKbps} * 1'000ULL;
}

inline SendLimits castLimitsFor(const VideoParams& video, uint32_t maxReferenceDistance) {
    SendLimits limits = limitsFor(video, 2U, maxReferenceDistance);
    limits.parityEnabled = false;
    return limits;
}

inline uint64_t unixEpochNowUs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
}

inline EndReason reasonFor(PictureStage stage) noexcept {
    return stage == PictureStage::Capture ? EndReason::CaptureFailed : EndReason::EncoderFailed;
}

inline const char* stageName(PictureStage stage) noexcept {
    return stage == PictureStage::Capture ? "capture" : "encode";
}

inline HostPlatform currentHostPlatform() noexcept { return satellite::currentHostPlatform(); }

// Forward-declared in screen_service.h; referenced here for hot-path sinks.
class IExternalMediaSink;

class ExternalPictureSink final : public IPictureSink {
  public:
    void reset(IExternalMediaSink* sink, uint64_t targetBps, uint32_t fps,
               uint32_t maxBytes) noexcept;
    void reconfigure(uint64_t targetBps, uint32_t fps, uint32_t maxBytes) noexcept;
    void detachSink() noexcept;
    void requestKeyframe() noexcept;
    void requestRepair(uint32_t refFrame) noexcept;
    void setTargetBitrateBps(uint64_t bps) noexcept;
    bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }
    uint32_t framesSent() const noexcept { return framesSent_.load(std::memory_order_relaxed); }

    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override;
    void onPicture(const EncodedPicture& picture) noexcept override;
    void onCannot() noexcept override;
    void onLeftOut() noexcept override {}
    void onBlocked(bool) noexcept override {}
    void onFailed(PictureStage stage, int64_t code) noexcept override;

  private:
    std::atomic<IExternalMediaSink*> sink_{nullptr};
    std::atomic<uint32_t> inFlight_{0U};
    std::atomic<uint64_t> targetBps_{20'000'000ULL};
    std::atomic<uint32_t> fps_{60U};
    std::atomic<uint32_t> maxBytes_{STREAM_MAX_FRAME_BYTES};
    std::atomic<bool> wantKeyframe_{true};
    std::atomic<bool> wantRepair_{false};
    std::atomic<uint32_t> repairRefFrame_{0U};
    std::atomic<uint32_t> nextFrame_{1U};
    std::atomic<uint32_t> lastFrame_{0U};
    std::atomic<uint32_t> framesSent_{0U};
    std::atomic<bool> failed_{false};
};

// AUD-8: overrides BOTH onSound (stereo) AND onAudio (discrete 5.1/7.1 Vorbis PCM)
// with zero heap allocations on the audio capture hot path!
class ExternalSoundSink final : public ISoundSink {
  public:
    void reset(IExternalMediaSink* sink, uint8_t channels) noexcept;
    void detachSink() noexcept;
    bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }

    void onSound(PcSoundBlock block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept override;
    void onAudio(const PcAudioBlock& block,
                 std::chrono::steady_clock::time_point capturedAt) noexcept override;
    void onSoundFailed(int64_t code) noexcept override;

  private:
    std::atomic<IExternalMediaSink*> sink_{nullptr};
    std::atomic<uint32_t> inFlight_{0U};
    std::atomic<uint8_t> channels_{2U};
    std::atomic<bool> failed_{false};
    std::array<float, PC_SOUND_BLOCK_FRAMES * AUDIO_MAX_CHANNELS> mixBuf_{};
};

class CursorLaneFanout final : public ICursorSink {
  public:
    void setTarget(ScreenLane* lane, PictureLink::Wake wake) noexcept;
    // Clears target_ (unconditionally if expected == nullptr, or via CAS if expected != nullptr)
    // and drains any in-flight onCursor() callbacks so `expected` can be safely freed.
    void clearTarget(ScreenLane* expected = nullptr) noexcept;
    ScreenLane* currentTarget() const noexcept { return target_.load(std::memory_order_acquire); }
    void onCursor(const CursorUpdate& update) noexcept override;

  private:
    void drainActiveCalls() noexcept;

    std::atomic<ScreenLane*> target_{nullptr};
    std::atomic<uint32_t> activeCalls_{0U};
    PictureLink::Wake wake_{};
};

struct AttachedPicture {
    uint32_t stream = 0U; // 0: the pipeline is stopped
    VideoParams video{};
    DisplayStrategy strategy = DisplayStrategy::Auto;
    HdrMode hdrMode = HdrMode::Auto;
    bool matchClientMode = true;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    bool blankPhysicalMonitors = false;
    std::string physicalDisplayId;
    uint8_t clientIdentitySlot = 1U;
    uint64_t bitsPerSecond = 0ULL;
    uint32_t maxFrameBytes = STREAM_MAX_FRAME_BYTES;
    PictureLink* link = nullptr;
    ScreenClock::time_point startedAt{};
};

struct AttachedMultiPicture {
    uint32_t stream = 0U;
    uint32_t pipelineId = 0U;
    bool isCast = false;
    bool isExternal = false;
    bool isVirtual = false;
    std::string displaySourceId;
    std::string hubSourceId;
    std::string osVirtualDisplayId;
    VideoParams video{};
    HdrMode hdrMode = HdrMode::Auto;
    DisplayStrategy strategy = DisplayStrategy::Auto;
    uint64_t externalGen = 0ULL;
    uint64_t capBps = 0ULL;
    bool blankAttempted = false;
    PictureLink* link = nullptr;
    ScreenClock::time_point startedAt{};
    std::optional<VideoParams> rejectedReconfigureVideo;
    std::optional<HdrMode> rejectedReconfigureHdrMode;
};

struct ActiveAudioSub {
    uint8_t channels = 0U;
    uint32_t ptimeMs = 5U;
    bool inbandFec = false;
    bool isExternal = false;
    uint64_t externalGen = 0U;
};

struct ActiveCastMedia {
    CastRef device = 0U;
    uint64_t laneId = 0ULL;
    std::string streamId;
    std::optional<cast::ReceiverStatus::Size> display;
    VideoParams video{};
    bool hasAudio = false;
    uint32_t audioPtimeMs = 20U;
    bool audioInbandFec = false;
    bool soundWanted = false;
    bool srtpReady = false;
    bool sctpEnabled = false;
    std::unique_ptr<IScreenDtlsTransport> dtls;
    std::unique_ptr<cast::SctpAssociation> sctp;
    std::optional<ScreenClock::time_point> dtlsTimeoutAt;
};

struct PendingVirtualAcquire {
    uint32_t streamId = 0U;
    std::string displaySourceId;
    VirtualDisplayAcquireSpec spec{};
};

} // namespace satellite::screen
