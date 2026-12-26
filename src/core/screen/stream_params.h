// SPDX-License-Identifier: LGPL-3.0-or-later

// What the host picks for a stream from what the viewer plays and what the PC can
// make (docs/contract.md, "What the host picks for a stream").
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/shard_plan.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

enum class VideoCodec : uint8_t { Hevc, H264 };
const char* videoCodecName(VideoCodec codec) noexcept;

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
    uint8_t maxAudioChannels = 0; // 0: it plays no sound the host can make
    bool runsAes256Gcm = false;
    ViewerLink link = ViewerLink::Wifi;
    bool operator==(const ViewerDescriptor&) const = default;
};

struct HostEncoder {
    VideoCodec codec = VideoCodec::H264;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    bool operator==(const HostEncoder&) const = default;
};

struct HostScreen {
    static constexpr size_t MAX_ENCODERS = 4;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 0;
    uint8_t encoderCount = 0;
    std::array<HostEncoder, MAX_ENCODERS> encoders{};
    bool hasAes = false;
    bool operator==(const HostScreen&) const = default;
};

struct VideoParams {
    VideoCodec codec = VideoCodec::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    bool operator==(const VideoParams&) const = default;
};

inline constexpr uint32_t AUDIO_SAMPLE_RATE = 48'000;
inline constexpr uint32_t AUDIO_FRAME_US = 5'000;
inline constexpr uint8_t AUDIO_MAX_CHANNELS = 2;
inline constexpr uint32_t STREAM_MAX_FRAME_BYTES = 4 * 1024 * 1024;
static_assert(STREAM_MAX_FRAME_BYTES <= MAX_FRAME_BYTES);

struct StreamParams {
    MediaCipher cipher = MediaCipher::ChaCha20Poly1305;
    std::optional<VideoParams> video;
    uint8_t audioChannels = 0; // 0: no sound on this stream
    uint8_t reportEveryFrames = 1;
    uint16_t viewerPort = 0;
    bool operator==(const StreamParams&) const = default;
};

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
