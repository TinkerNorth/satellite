// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/synthetic_picture.h"

#include "core/bits.h"

#include <algorithm>
#include <array>

namespace satellite::screen {

namespace {

// How far back a frame may predict: as a hardware encoder with a few references.
constexpr uint32_t REFERENCES = 4;
constexpr uint32_t KEYFRAME_TIMES = 3; // the target of an ordinary frame
constexpr uint32_t SMALLEST_FRAME = 64;
constexpr uint32_t UNCHANGED_FRAME = 1'200; // the target at most, as the rest is
constexpr std::array<uint8_t, 5> KEYFRAME_START{0, 0, 0, 1, 0x65}; // an H.264 IDR slice
constexpr std::array<uint8_t, 5> FRAME_START{0, 0, 0, 1, 0x41};

uint32_t sizeOf(const PictureOrder& order) {
    // An encoder holds its target on average and never exactly.
    const uint32_t wander = 80 + order.frame * 7 % 41; // 80 to 120 percent
    const bool keyframe = order.kind == PictureOrderKind::Keyframe;
    uint64_t target = uint64_t{order.targetBytes} * (keyframe ? KEYFRAME_TIMES : 1);
    if (order.kind == PictureOrderKind::Again) target = std::min<uint64_t>(target, UNCHANGED_FRAME);
    const uint64_t bytes = std::max<uint64_t>(target * wander / 100, SMALLEST_FRAME);
    return static_cast<uint32_t>(std::min<uint64_t>(bytes, order.maxBytes));
}

} // namespace

HostScreen SyntheticPicture::fullHd() {
    HostScreen screen;
    screen.width = 1920;
    screen.height = 1080;
    screen.refreshHz = 60;
    screen.encoderCount = 2;
    screen.encoders[0] = {VideoCodec::H264, 4096, 4096};
    screen.encoders[1] = {VideoCodec::Hevc, 8192, 8192};
    return screen;
}

PictureSupport SyntheticPicture::support() {
    const std::lock_guard<std::mutex> lock(screenMutex_);
    PictureSupport out;
    out.reason = PictureReason::None;
    out.screen = screen_;
    out.encoderName = "synthetic";
    out.maxReferenceDistance = REFERENCES;
    return out;
}

void SyntheticPicture::setScreen(const HostScreen& screen) {
    {
        const std::lock_guard<std::mutex> lock(screenMutex_);
        screen_ = screen;
    }
    if (changed_) changed_();
}

void SyntheticPicture::fill(std::span<uint8_t> out, uint32_t frame, bool keyframe) noexcept {
    uint64_t state = frame;
    for (uint8_t& byte : out) {
        // The low bit is always set, so no start code appears inside a frame.
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        byte = bits::lowByte(bits::u32(static_cast<uint8_t>(state >> 56U)) | 1U);
    }
    const auto& start = keyframe ? KEYFRAME_START : FRAME_START;
    std::copy_n(start.begin(), std::min(start.size(), out.size()), out.begin());
}

PictureStartResult SyntheticPicture::start(const PictureStart& what, IPictureSink& sink) {
    stop();
    stopping_.store(false, std::memory_order_seq_cst);
    activeStart_ = what;
    frame_.assign(what.maxFrameBytes, 0);
    thread_ = std::thread([this, &sink] { run(activeStart_, sink); });
    PictureStartResult out;
    out.started = true;
    return out;
}

void SyntheticPicture::stop() {
    if (!thread_.joinable()) return;
    stopping_.store(true, std::memory_order_seq_cst);
    wake_.notify();
    thread_.join();
}

void SyntheticPicture::setStill(bool still) noexcept {
    still_.store(still, std::memory_order_seq_cst);
    wake_.notify();
}

void SyntheticPicture::setBlocked(bool blocked) noexcept {
    blocked_.store(blocked, std::memory_order_seq_cst);
    wake_.notify();
}

void SyntheticPicture::run(const PictureStart& what, IPictureSink& sink) noexcept {
    using Clock = std::chrono::steady_clock;
    const auto interval = std::chrono::nanoseconds(1'000'000'000 / std::max(what.video.fps, 1U));
    Clock::time_point picturedAt = Clock::now();
    Clock::time_point nextPictureAt = picturedAt;
    bool fresh = false; // a picture came that no frame shows yet
    while (!stopping_.load(std::memory_order_seq_cst)) {
        const bool blocked = blocked_.load(std::memory_order_seq_cst);
        sink.onBlocked(blocked);
        const auto now = Clock::now();
        if (now >= nextPictureAt) {
            if (!still_.load(std::memory_order_seq_cst)) {
                picturedAt = nextPictureAt;
                fresh = true;
            }
            nextPictureAt = std::max(nextPictureAt + interval, now);
        }
        const std::optional<PictureOrder> order = blocked ? std::nullopt : sink.takeOrder(fresh);
        if (order) {
            const uint32_t bytes = std::min(sizeOf(*order), what.maxFrameBytes);
            const std::span<uint8_t> out = std::span(frame_).first(bytes);
            fill(out, order->frame, order->kind == PictureOrderKind::Keyframe);
            EncodedPicture picture;
            picture.annexB = out;
            picture.frame = order->frame;
            picture.refFrame = order->refFrame;
            picture.capturedAt = picturedAt;
            picture.encodeUs = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - now).count());
            picture.hdr10 = what.video.hdr10 && what.hdrMode != HdrMode::Sdr;
            sink.onPicture(picture);
            fresh = false;
            continue;
        }
        wake_.wait(nextPictureAt);
    }
}

} // namespace satellite::screen
