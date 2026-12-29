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

std::optional<VideoCodec> toVideoCodec(CodecPreference pref) noexcept {
    switch (pref) {
    case CodecPreference::Auto:
        return std::nullopt;
    case CodecPreference::H264:
        return VideoCodec::H264;
    case CodecPreference::Hevc:
        return VideoCodec::Hevc;
    case CodecPreference::Av1:
        return VideoCodec::Av1;
    case CodecPreference::PyroWave:
        return VideoCodec::PyroWave;
    }
    return std::nullopt;
}

bool codecSupportsHdr10(VideoCodec codec) noexcept {
    return codec == VideoCodec::Hevc || codec == VideoCodec::Av1 || codec == VideoCodec::PyroWave;
}

} // namespace

const char* videoCodecName(VideoCodec codec) noexcept {
    switch (codec) {
    case VideoCodec::Hevc:
        return "hevc";
    case VideoCodec::H264:
        return "h264";
    case VideoCodec::Av1:
        return "av1";
    case VideoCodec::PyroWave:
        return "pyrowave";
    }
    return "";
}

QuickSettings mergeQuickSettings(QuickSettings current, const QuickSettings& patch) noexcept {
    if (patch.targetWidth) {
        current.targetWidth = (*patch.targetWidth >= 2U) ? patch.targetWidth : std::nullopt;
        if (!patch.maxWidth) current.maxWidth.reset();
    }
    if (patch.targetHeight) {
        current.targetHeight = (*patch.targetHeight >= 2U) ? patch.targetHeight : std::nullopt;
        if (!patch.maxHeight) current.maxHeight.reset();
    }
    if (patch.maxWidth) {
        current.maxWidth = (*patch.maxWidth >= 2U) ? patch.maxWidth : std::nullopt;
        if (!patch.targetWidth) current.targetWidth.reset();
    }
    if (patch.maxHeight) {
        current.maxHeight = (*patch.maxHeight >= 2U) ? patch.maxHeight : std::nullopt;
        if (!patch.targetHeight) current.targetHeight.reset();
    }
    if (patch.maxFps) { current.maxFps = (*patch.maxFps >= 1U) ? patch.maxFps : std::nullopt; }
    if (patch.maxBitrateKbps) {
        current.maxBitrateKbps =
            (*patch.maxBitrateKbps >= 5'000U && *patch.maxBitrateKbps <= 250'000U)
                ? patch.maxBitrateKbps
                : std::nullopt;
    }
    if (patch.hdr) { current.hdr = (*patch.hdr == HdrMode::Auto) ? std::nullopt : patch.hdr; }
    if (patch.codec) {
        current.codec = (*patch.codec == CodecPreference::Auto) ? std::nullopt : patch.codec;
    }
    if (patch.chroma) { current.chroma = patch.chroma; }
    if (patch.audioChannels) {
        current.audioChannels = (*patch.audioChannels >= 1U) ? patch.audioChannels : std::nullopt;
    }
    if (patch.pacingMode) { current.pacingMode = patch.pacingMode; }
    if (patch.displayStrategy) {
        current.displayStrategy = (*patch.displayStrategy == DisplayStrategyPreference::Auto)
                                      ? std::nullopt
                                      : patch.displayStrategy;
    }
    if (patch.soundStrategy) {
        current.soundStrategy =
            (*patch.soundStrategy == SoundStrategy::Auto) ? std::nullopt : patch.soundStrategy;
    }
    return current;
}

ViewerDescriptor applyQuickSettings(const ViewerDescriptor& base, const QuickSettings& qs,
                                    bool virtualDisplayActive) noexcept {
    ViewerDescriptor v = base;
    if (qs.targetWidth && *qs.targetWidth >= 2U) { v.displayWidth = *qs.targetWidth; }
    if (qs.targetHeight && *qs.targetHeight >= 2U) { v.displayHeight = *qs.targetHeight; }
    if (!qs.targetWidth && !qs.targetHeight) {
        if (virtualDisplayActive && qs.maxWidth && qs.maxHeight && *qs.maxWidth >= 2U &&
            *qs.maxHeight >= 2U) {
            // Intentional resolution target (including supersampling) when virtual display is live.
            v.displayWidth = *qs.maxWidth;
            v.displayHeight = *qs.maxHeight;
        } else {
            if (qs.maxWidth && *qs.maxWidth >= 2U) {
                v.displayWidth =
                    v.displayWidth == 0 ? *qs.maxWidth : std::min(v.displayWidth, *qs.maxWidth);
            }
            if (qs.maxHeight && *qs.maxHeight >= 2U) {
                v.displayHeight =
                    v.displayHeight == 0 ? *qs.maxHeight : std::min(v.displayHeight, *qs.maxHeight);
            }
        }
    }
    if (qs.maxFps && *qs.maxFps >= 1U) {
        if (virtualDisplayActive) {
            v.displayRefreshHz = *qs.maxFps;
        } else {
            v.displayRefreshHz =
                v.displayRefreshHz == 0 ? *qs.maxFps : std::min(v.displayRefreshHz, *qs.maxFps);
        }
    }
    if (qs.audioChannels && *qs.audioChannels > 0U && v.maxAudioChannels > 0U) {
        v.maxAudioChannels = std::min(v.maxAudioChannels, *qs.audioChannels);
        // Explicit user choice overrides preferredAudioChannels up to base.maxAudioChannels.
        v.preferredAudioChannels = 0U;
    }
    const size_t n = std::min<size_t>(v.videoCount, v.video.size());
    if (qs.hdr) {
        if (*qs.hdr == HdrMode::Sdr) {
            v.displayHdr10 = false;
            for (size_t i = 0; i < n; ++i) v.video[i].hdr10 = false;
        } else if (*qs.hdr == HdrMode::Hdr10) {
            // Clamp HDR10 quick setting against the viewer's advertised display HDR10
            // support and 10-bit codec capability so forcing HDR10 on an SDR-only
            // client never produces unplayable PQ frames (P1-7).
            v.displayHdr10 = base.displayHdr10;
            for (size_t i = 0; i < n; ++i) {
                v.video[i].hdr10 = base.displayHdr10 && codecSupportsHdr10(v.video[i].codec);
            }
        }
    }
    if (qs.chroma) {
        const bool want444 = (*qs.chroma == ChromaSubsampling::Yuv444);
        for (size_t i = 0; i < n; ++i) v.video[i].chroma444 = want444;
    }
    if (qs.codec) {
        if (const std::optional<VideoCodec> target = toVideoCodec(*qs.codec); target && n > 1U) {
            for (size_t i = 0; i < n; ++i) {
                if (v.video[i].codec == *target) {
                    std::rotate(v.video.begin(), v.video.begin() + static_cast<std::ptrdiff_t>(i),
                                v.video.begin() + static_cast<std::ptrdiff_t>(i + 1));
                    break;
                }
            }
        }
    }
    return v;
}

std::optional<VideoParams> pickVideo(const ViewerDescriptor& viewer,
                                     const HostScreen& host) noexcept {
    constexpr uint32_t SMALLEST_SIDE = 2;
    const Size source{host.width, host.height};
    if (std::min(source.width, source.height) < SMALLEST_SIDE) return std::nullopt;
    const bool virtualMatchClient =
        isVirtualDisplayStrategy(host.displayMode) && host.matchClientMode;
    const std::span<const ViewerVideo> entries =
        std::span(viewer.video).first(std::min<size_t>(viewer.videoCount, viewer.video.size()));
    for (const ViewerVideo& entry : entries) {
        const Size box{std::min(entry.maxWidth, viewer.displayWidth),
                       std::min(entry.maxHeight, viewer.displayHeight)};
        const uint32_t fps = std::min({host.refreshHz, entry.maxFps, viewer.displayRefreshHz});
        if (std::min(box.width, box.height) < SMALLEST_SIDE || fps == 0) continue;
        // Virtual display with matchClientMode creates a display matching the client's exact
        // aspect ratio (16:10, 21:9, etc.) clamped only to the host's virtual envelope.
        // Physical mirror preserves the physical monitor's fixed aspect ratio.
        const Size size = virtualMatchClient ? fitInside(box, source) : fitInside(source, box);
        const HostEncoder* const encoder = findEncoder(host, entry.codec, size.width, size.height);
        if (encoder == nullptr) continue;

        const bool hdr10 = host.hdrMode != HdrMode::Sdr && host.hdr10 && encoder->hdr10 &&
                           entry.hdr10 && codecSupportsHdr10(entry.codec);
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
        video.chroma = (entry.chroma444 && encoder->chroma444) ? ChromaSubsampling::Yuv444
                                                               : ChromaSubsampling::Yuv420;
        video.fecGf16 = entry.fecGf16 || entry.codec == VideoCodec::PyroWave;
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
    const uint8_t maxCh = std::min(viewer.maxAudioChannels, AUDIO_MAX_CHANNELS);
    const uint8_t ch = (viewer.preferredAudioChannels > 0U)
                           ? std::min(maxCh, viewer.preferredAudioChannels)
                           : maxCh;
    if (ch >= 8U) return 8U;
    if (ch >= 6U) return 6U;
    if (ch >= 2U) return 2U;
    return ch; // 0 or 1
}

PictureRates pickRates(const VideoParams& video) noexcept {
    // Hundredths of a bit for each pixel. HEVC/AV1 need less than H.264 for the
    // same picture; PyroWave intra-only wavelet uses more headroom on LAN.
    constexpr uint64_t START_H264 = 16;
    constexpr uint64_t START_HEVC = 11;
    constexpr uint64_t START_AV1 = 9;
    constexpr uint64_t START_PYROWAVE = 24;
    constexpr uint64_t CAP_TIMES_START = 3;
    constexpr uint64_t FLOOR_BPS = 2'000'000;
    constexpr uint64_t CAP_BPS = 150'000'000;
    const uint64_t pixels = uint64_t{video.width} * video.height * video.fps;
    uint64_t perPixel = START_H264;
    switch (video.codec) {
    case VideoCodec::H264:
        perPixel = START_H264;
        break;
    case VideoCodec::Hevc:
        perPixel = START_HEVC;
        break;
    case VideoCodec::Av1:
        perPixel = START_AV1;
        break;
    case VideoCodec::PyroWave:
        perPixel = START_PYROWAVE;
        break;
    }
    const uint64_t start = std::clamp(pixels * perPixel / 100, FLOOR_BPS, CAP_BPS);
    return {start, FLOOR_BPS, std::min(start * CAP_TIMES_START, CAP_BPS)};
}

} // namespace satellite::screen
