// SPDX-License-Identifier: LGPL-3.0-or-later

// What the host picks for a stream from what the viewer plays and what the PC can
// make (docs/contract.md, "What the host picks for a stream").
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/media_wire.h"
#include "core/screen/shard_plan.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace satellite::screen {

enum class VideoCodec : uint8_t { Hevc, H264, Av1, PyroWave };
const char* videoCodecName(VideoCodec codec) noexcept;

enum class ChromaSubsampling : uint8_t { Yuv420, Yuv444 };
constexpr const char* chromaSubsamplingName(ChromaSubsampling chroma) noexcept {
    return chroma == ChromaSubsampling::Yuv444 ? "444" : "420";
}

enum class PacingMode : uint8_t {
    Balanced = 0,
    LowestLatency = 1,
    Smooth = 2,
};

constexpr const char* pacingModeName(PacingMode mode) noexcept {
    switch (mode) {
    case PacingMode::LowestLatency:
        return "lowest_latency";
    case PacingMode::Balanced:
        return "balanced";
    case PacingMode::Smooth:
        return "smooth";
    }
    return "balanced";
}

constexpr std::optional<PacingMode> parsePacingMode(std::string_view text) noexcept {
    if (text == "lowest_latency") return PacingMode::LowestLatency;
    if (text == "balanced") return PacingMode::Balanced;
    if (text == "smooth") return PacingMode::Smooth;
    return std::nullopt;
}

enum class CodecPreference : uint8_t {
    Auto = 0,
    H264 = 1,
    Hevc = 2,
    Av1 = 3,
    PyroWave = 4,
};

enum class DisplayStrategyPreference : uint8_t {
    Auto = 0,
    Virtual = 1,
    Physical = 2,
};

// Additive Protocol 7 / D-101 / D-103 stream quick-settings overrides on POST /api/screen.
// std::nullopt = field omitted (preserve existing override when patching an active stream).
// Explicit 0 / Auto clears the override back to Auto, restoring base viewer capabilities.
struct QuickSettings {
    std::optional<uint32_t> targetWidth;
    std::optional<uint32_t> targetHeight;
    std::optional<uint32_t> maxWidth;
    std::optional<uint32_t> maxHeight;
    std::optional<uint32_t> maxFps;
    std::optional<uint32_t> maxBitrateKbps; // 0 = Auto (clear override), 5000..250000 = manual cap
    std::optional<HdrMode> hdr;
    std::optional<CodecPreference> codec;
    std::optional<ChromaSubsampling> chroma;
    std::optional<uint8_t> audioChannels; // 0 = Auto, 1..8 = cap
    std::optional<PacingMode> pacingMode;
    std::optional<DisplayStrategyPreference> displayStrategy;
    std::optional<SoundStrategy> soundStrategy;
    bool operator==(const QuickSettings&) const = default;
};

constexpr uint32_t audioBitrateKbpsForChannels(uint8_t channels) noexcept {
    if (channels >= 8U) return 320U;
    if (channels >= 6U) return 256U;
    if (channels == 1U) return 80U;
    return 128U;
}

constexpr bool isRateTuningOnly(const QuickSettings& patch) noexcept {
    return !patch.targetWidth && !patch.targetHeight && !patch.maxWidth && !patch.maxHeight &&
           !patch.maxFps && !patch.hdr && !patch.codec && !patch.chroma && !patch.audioChannels &&
           !patch.displayStrategy && !patch.soundStrategy &&
           (patch.maxBitrateKbps.has_value() || patch.pacingMode.has_value());
}

// How the host produces the frames it encodes: mirroring an active desktop
// display or rendering onto a dedicated virtual display (D-96).
enum class CaptureStrategy : uint8_t { Mirror, Virtual };

constexpr const char* captureStrategyName(CaptureStrategy strategy) noexcept {
    switch (strategy) {
    case CaptureStrategy::Mirror:
        return "mirror";
    case CaptureStrategy::Virtual:
        return "virtual";
    }
    return "mirror";
}

// `Wifi` also stands for a value the host does not know.
enum class ViewerLink : uint8_t { Wifi, Ethernet, Usb };

struct ViewerVideo {
    VideoCodec codec = VideoCodec::H264;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    uint32_t maxFps = 0;
    bool hdr10 = false;
    bool chroma444 = false;
    bool fecGf16 = false;
    bool operator==(const ViewerVideo&) const = default;
};

inline constexpr size_t VIEWER_SALT_BYTES = 16;
using ViewerSalt = std::array<uint8_t, VIEWER_SALT_BYTES>;

// The PUT's `viewer`. Codecs the host does not know are left out by whoever reads
// the JSON; the order of the rest is the viewer's preference.
struct ViewerDescriptor {
    static constexpr size_t MAX_VIDEO = 8;

    uint16_t port = 0;
    // The viewer's half of its streams' keys. No view of the state holds it.
    ViewerSalt salt{};
    uint8_t videoCount = 0;
    std::array<ViewerVideo, MAX_VIDEO> video{};
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint32_t displayRefreshHz = 0;
    uint8_t maxAudioChannels = 0;       // 0: it plays no sound the host can make
    uint8_t preferredAudioChannels = 0; // 0: unset (use maxAudioChannels on Auto)
    bool runsAes256Gcm = false;
    ViewerLink link = ViewerLink::Wifi;
    // Additive D-95 viewer hints (default false for pre-D-95 Protocol 6 clients).
    bool displayHdr10 = false;
    uint32_t displayMaxLuminanceNits = 0;
    bool cursor = false;
    // Additive D-103 hint: client handles live mid-stream codec/chroma switches on same streamId.
    bool liveCodecSwitch = false;
    // Additive Round-3 hint: client handles live in-band audio channel switches on same streamId.
    bool liveAudioSwitch = false;
    bool operator==(const ViewerDescriptor&) const = default;
};

struct HostEncoder {
    VideoCodec codec = VideoCodec::H264;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    bool hdr10 = false;
    bool chroma444 = false;
    bool operator==(const HostEncoder&) const = default;
};

struct HostScreen {
    static constexpr size_t MAX_ENCODERS = 8;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 0;
    uint8_t encoderCount = 0;
    std::array<HostEncoder, MAX_ENCODERS> encoders{};
    bool hasAes = false;
    // Additive D-95 host display/pipeline attributes (default SDR physical mirror).
    bool hdr10 = false;
    HdrMode hdrMode = HdrMode::Auto;
    DisplayStrategy displayMode = DisplayStrategy::PhysicalMirror;
    uint32_t virtualRefreshHz = 0;
    bool cursorChannel = false;
    // Additive D-103: true when virtual display mode matching is active so pickVideo preserves
    // the client's native aspect ratio (including 16:10 / ultrawide) up to the virtual ceiling.
    bool matchClientMode = false;
    bool operator==(const HostScreen&) const = default;
};

struct VideoParams {
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    // Additive D-95 negotiated dynamic range & display descriptors.
    bool hdr10 = false;
    uint8_t bitDepth = 8;
    DisplayStrategy displayMode = DisplayStrategy::PhysicalMirror;
    uint32_t virtualRefreshHz = 0;
    bool cursorChannel = false;
    ChromaSubsampling chroma = ChromaSubsampling::Yuv420;
    bool fecGf16 = false;
    bool operator==(const VideoParams&) const = default;
};

constexpr const char* hdrDynamicRangeName(bool hdr10) noexcept { return hdr10 ? "hdr10" : "sdr"; }
constexpr const char* videoColorSpaceName(bool hdr10) noexcept {
    return hdr10 ? "bt2020pq" : "bt709";
}

inline constexpr uint32_t AUDIO_SAMPLE_RATE = 48'000;
inline constexpr uint32_t AUDIO_FRAME_US = 5'000;
inline constexpr uint8_t AUDIO_MAX_CHANNELS = 8;
inline constexpr uint32_t STREAM_MAX_FRAME_BYTES = 4 * 1024 * 1024;
static_assert(STREAM_MAX_FRAME_BYTES <= MAX_FRAME_BYTES);

constexpr const char* audioChannelLayoutName(uint8_t channels) noexcept {
    switch (channels) {
    case 1:
        return "1.0";
    case 2:
        return "2.0";
    case 6:
        return "5.1";
    case 8:
        return "7.1";
    default:
        return "2.0";
    }
}

struct StreamParams {
    MediaCipher cipher = MediaCipher::ChaCha20Poly1305;
    std::optional<VideoParams> video;
    uint8_t audioChannels = 0; // 0: no sound on this stream
    uint8_t reportEveryFrames = 1;
    uint16_t viewerPort = 0;
    bool operator==(const StreamParams&) const = default;
};

// Merges a sparse QuickSettings patch onto an active stream's normalized QuickSettings,
// collapsing explicit 0 / Auto sentinels back to std::nullopt so Auto cleanly restores defaults.
QuickSettings mergeQuickSettings(QuickSettings current, const QuickSettings& patch) noexcept;

// Applies normalized QuickSettings onto an immutable base ViewerDescriptor so reverting any knob
// back to Auto restores the client's original native display and codec capabilities.
ViewerDescriptor applyQuickSettings(const ViewerDescriptor& base, const QuickSettings& qs,
                                    bool virtualDisplayActive = false) noexcept;

// The picture for the first of the viewer's codecs the host can encode, or nothing
// when there is none.
std::optional<VideoParams> pickVideo(const ViewerDescriptor& viewer,
                                     const HostScreen& host) noexcept;
MediaCipher pickCipher(const ViewerDescriptor& viewer, const HostScreen& host) noexcept;
// Where a picture's rate starts and between what it moves. The start is what the
// size and the rate need to look right on a desktop; reports take it from there.
struct PictureRates {
    uint64_t startBps = 0;
    uint64_t floorBps = 0;
    uint64_t capBps = 0;
};
PictureRates pickRates(const VideoParams& video) noexcept;
uint8_t pickReportEveryFrames(ViewerLink link) noexcept;
uint8_t pickAudioChannels(const ViewerDescriptor& viewer) noexcept;

} // namespace satellite::screen
