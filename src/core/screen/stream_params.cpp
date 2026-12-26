// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_params.h"

#include <span>

namespace satellite::screen {

namespace {

constexpr uint8_t REPORT_EVERY_FRAMES_WIRED = 1;
constexpr uint8_t REPORT_EVERY_FRAMES_WIFI = 4;

struct Size {
    uint32_t width = 0;
    uint32_t height = 0;
};

// The nearest whole number, then down to an even one.
uint32_t scaledEven(uint32_t side, uint32_t numerator, uint32_t denominator) noexcept {
    const uint64_t scaled =
        (uint64_t{side} * numerator + denominator / 2) / std::max(denominator, 1U);
    return static_cast<uint32_t>(std::max<uint64_t>(scaled / 2 * 2, 2));
}

// The source inside the box, never larger than itself, both sides even.
Size fitInside(const Size& source, const Size& box) noexcept {
    const uint32_t width = std::min(source.width, box.width);
    const uint32_t height = std::min(source.height, box.height);
    // The side with the less room sets the scale of both.
    if (uint64_t{width} * source.height <= uint64_t{height} * source.width) {
        return {scaledEven(width, 1, 1), scaledEven(source.height, width, source.width)};
    }
    return {scaledEven(source.width, height, source.height), scaledEven(height, 1, 1)};
}

const HostEncoder* findEncoder(const HostScreen& host, VideoCodec codec, uint32_t width,
                               uint32_t height) noexcept {
    const std::span<const HostEncoder> encoders =
        std::span(host.encoders).first(std::min<size_t>(host.encoderCount, host.encoders.size()));
    const auto it = std::find_if(encoders.begin(), encoders.end(), [&](const HostEncoder& encoder) {
        return encoder.codec == codec && width <= encoder.maxWidth && height <= encoder.maxHeight;
    });
    return it != encoders.end() ? &(*it) : nullptr;
}

} // namespace

const char* videoCodecName(VideoCodec codec) noexcept {
    switch (codec) {
    case VideoCodec::Hevc:
        return "hevc";
    case VideoCodec::H264:
        return "h264";
    }
    return "";
}

std::optional<VideoParams> pickVideo(const ViewerDescriptor& viewer,
                                     const HostScreen& host) noexcept {
    constexpr uint32_t SMALLEST_SIDE = 2;
    const Size source{host.width, host.height};
    if (std::min(source.width, source.height) < SMALLEST_SIDE) return std::nullopt;
    const std::span<const ViewerVideo> entries =
        std::span(viewer.video).first(std::min<size_t>(viewer.videoCount, viewer.video.size()));
    for (const ViewerVideo& entry : entries) {
        const Size box{std::min(entry.maxWidth, viewer.displayWidth),
                       std::min(entry.maxHeight, viewer.displayHeight)};
        const uint32_t fps = std::min({host.refreshHz, entry.maxFps, viewer.displayRefreshHz});
        if (std::min(box.width, box.height) < SMALLEST_SIDE || fps == 0) continue;
        const Size size = fitInside(source, box);
        const HostEncoder* const encoder = findEncoder(host, entry.codec, size.width, size.height);
        if (encoder == nullptr) continue;

        const bool hdr10 = host.hdrMode != HdrMode::Sdr && host.hdr10 && encoder->hdr10 &&
                           entry.hdr10 && entry.codec == VideoCodec::Hevc;
        VideoParams video;
        video.codec = entry.codec;
        video.width = size.width;
        video.height = size.height;
        video.fps = fps;
        video.hdr10 = hdr10;
        video.bitDepth = hdr10 ? 10U : 8U;
        video.displayMode = host.displayMode;
        video.virtualRefreshHz = host.virtualRefreshHz;
        video.cursorChannel = viewer.cursor && host.cursorChannel;
        return video;
    }
    return std::nullopt;
}

MediaCipher pickCipher(const ViewerDescriptor& viewer, const HostScreen& host) noexcept {
    return viewer.runsAes256Gcm && host.hasAes ? MediaCipher::Aes256Gcm
                                               : MediaCipher::ChaCha20Poly1305;
}

uint8_t pickReportEveryFrames(ViewerLink link) noexcept {
    switch (link) {
    case ViewerLink::Wifi:
        return REPORT_EVERY_FRAMES_WIFI;
    case ViewerLink::Ethernet:
    case ViewerLink::Usb:
        return REPORT_EVERY_FRAMES_WIRED;
    }
    return REPORT_EVERY_FRAMES_WIFI;
}

uint8_t pickAudioChannels(const ViewerDescriptor& viewer) noexcept {
    return std::min(viewer.maxAudioChannels, AUDIO_MAX_CHANNELS);
}

PictureRates pickRates(const VideoParams& video) noexcept {
    // Hundredths of a bit for each pixel. HEVC needs about a third less than H.264
    // for the same picture.
    constexpr uint64_t START_H264 = 16;
    constexpr uint64_t START_HEVC = 11;
    constexpr uint64_t CAP_TIMES_START = 3;
    constexpr uint64_t FLOOR_BPS = 2'000'000;
    constexpr uint64_t CAP_BPS = 150'000'000;
    const uint64_t pixels = uint64_t{video.width} * video.height * video.fps;
    const uint64_t perPixel = video.codec == VideoCodec::Hevc ? START_HEVC : START_H264;
    const uint64_t start = std::clamp(pixels * perPixel / 100, FLOOR_BPS, CAP_BPS);
    return {start, FLOOR_BPS, std::min(start * CAP_TIMES_START, CAP_BPS)};
}

} // namespace satellite::screen
