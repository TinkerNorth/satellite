// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal shared helpers & hot-path sink types used by ScreenService and its
// RoleOwned<..., ThreadRole::ScreenWorker> supervisors. Zero locks, zero OS headers.
#pragma once

#include "core/cast/receiver_messages.h"
#include "core/cast/sctp_codec.h"
#include "core/screen/apps_port.h"
#include "core/screen/audio_mix_matrix.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/picture_port.h"
#include "core/screen/screen_domain_types.h"
#include "core/screen/sound_port.h"
#include "core/screen/stream_params.h"
#include "core/screen/virtual_display_pool.h"
#include "net/dtls_transport.h"
#include "net/screen_lane.h"

#include <sodium.h>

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

inline std::string randomIceToken(size_t length) {
    static constexpr std::string_view ALPHABET =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out(length, 'A');
    std::vector<uint8_t> raw(length, 0U);
    randombytes_buf(raw.data(), raw.size());
    for (size_t i = 0U; i < length; ++i) { out[i] = ALPHABET[raw[i] & 0x3FU]; }
    return out;
}

inline uint32_t randomNonZero32() {
    uint32_t value = 0U;
    while (value == 0U) { value = randombytes_random(); }
    return value;
}

inline uint64_t unixEpochNowUs() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
}

inline std::optional<uint32_t> parseIpv4Nbo(std::string_view text) noexcept {
    std::array<uint8_t, 4> octets{};
    size_t pos = 0U;
    for (size_t i = 0U; i < 4U; ++i) {
        if (pos >= text.size()) { return std::nullopt; }
        uint32_t val = 0U;
        size_t digits = 0U;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            val = val * 10U + static_cast<uint32_t>(text[pos] - '0');
            if (val > 255U) { return std::nullopt; }
            ++pos;
            ++digits;
        }
        if (digits == 0U) { return std::nullopt; }
        octets[i] = static_cast<uint8_t>(val);
        if (i < 3U) {
            if (pos >= text.size() || text[pos] != '.') { return std::nullopt; }
            ++pos;
        }
    }
    if (pos != text.size()) { return std::nullopt; }
    uint32_t out = 0U;
    out |= static_cast<uint32_t>(octets[0]);
    out |= static_cast<uint32_t>(octets[1]) << 8U;
    out |= static_cast<uint32_t>(octets[2]) << 16U;
    out |= static_cast<uint32_t>(octets[3]) << 24U;
    return out;
}

inline EndReason reasonFor(PictureStage stage) noexcept {
    return stage == PictureStage::Capture ? EndReason::CaptureFailed : EndReason::EncoderFailed;
}

inline const char* stageName(PictureStage stage) noexcept {
    return stage == PictureStage::Capture ? "capture" : "encode";
}

inline HostPlatform currentHostPlatform() noexcept {
#if defined(_WIN32)
    return HostPlatform::Windows;
#elif defined(__APPLE__)
    return HostPlatform::MacOS;
#else
    return HostPlatform::Linux;
#endif
}

inline std::string encodeBase64DataUrl(std::string_view mimeType, std::string_view bytes,
                                       size_t maxTotalBytes = CAST_LAUNCH_ART_DATA_URL_MAX_BYTES) {
    if (mimeType.empty() || bytes.empty()) { return {}; }
    const size_t prefixLen = 5U + mimeType.size() + 8U; // "data:" + mime + ";base64,"
    const size_t b64Len = ((bytes.size() + 2U) / 3U) * 4U;
    if (prefixLen + b64Len > maxTotalBytes) { return {}; }
    static constexpr char B64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(prefixLen + b64Len);
    out.append("data:");
    out.append(mimeType);
    out.append(";base64,");
    size_t i = 0U;
    while (i + 3U <= bytes.size()) {
        const uint32_t v = (static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << 16U) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[i + 1U])) << 8U) |
                           static_cast<uint32_t>(static_cast<uint8_t>(bytes[i + 2U]));
        out.push_back(B64[(v >> 18U) & 0x3FU]);
        out.push_back(B64[(v >> 12U) & 0x3FU]);
        out.push_back(B64[(v >> 6U) & 0x3FU]);
        out.push_back(B64[v & 0x3FU]);
        i += 3U;
    }
    const size_t rem = bytes.size() - i;
    if (rem == 1U) {
        const uint32_t v = static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << 16U;
        out.push_back(B64[(v >> 18U) & 0x3FU]);
        out.push_back(B64[(v >> 12U) & 0x3FU]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2U) {
        const uint32_t v = (static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << 16U) |
                           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[i + 1U])) << 8U);
        out.push_back(B64[(v >> 18U) & 0x3FU]);
        out.push_back(B64[(v >> 12U) & 0x3FU]);
        out.push_back(B64[(v >> 6U) & 0x3FU]);
        out.push_back('=');
    }
    return out;
}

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
    std::string displaySourceId;
    VideoParams video{};
    uint64_t capBps = 0ULL;
    PictureLink* link = nullptr;
    ScreenClock::time_point startedAt{};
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
    std::unique_ptr<net::DtlsTransport> dtls;
    std::unique_ptr<cast::SctpAssociation> sctp;
    std::optional<ScreenClock::time_point> dtlsTimeoutAt;
};

struct PendingVirtualAcquire {
    uint32_t streamId = 0U;
    std::string displaySourceId;
    VirtualDisplayAcquireSpec spec{};
};

} // namespace satellite::screen
