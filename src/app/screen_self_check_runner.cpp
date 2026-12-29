// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_self_check_runner.h"

#include "app/screen_service.h"

#include <algorithm>
#include <chrono>
#include <mutex>

namespace satellite::screen {

using namespace std::chrono_literals;

namespace {
constexpr auto CHECK_RUNS_FOR = 1s;
constexpr auto CHECK_HEARS_WITHIN = 300ms;
constexpr auto LIVE_LOOK_EVERY = 20ms;
} // namespace

std::optional<ScreenSelfCheckRunner::PictureBreak>
ScreenSelfCheckRunner::whatBroke(const PictureLink& link, uint32_t frames) {
    if (const std::optional<PictureLink::Failure> failure = link.failure()) {
        return PictureBreak{failure->stage, "it stopped by itself", failure->code};
    }
    if (frames != 0U) { return std::nullopt; }
    const std::optional<PictureLink::Owed> owed = link.owed(ScreenClock::now());
    return PictureBreak{owed ? owed->stage : PictureStage::Capture, "no frame came", 0};
}

ScreenCheck ScreenSelfCheckRunner::runCheck(ScreenService& svc) {
    ScreenCheck out;
    const auto step = [&svc](CheckStep now) {
        svc.checkStep_.store(now, std::memory_order_seq_cst);
    };
    step(CheckStep::Capture);
    ScreenService::HostSupport host = svc.refreshSupport();
    if (host.picture.reason == PictureReason::NotPermitted) {
        blockingRegion("screen.consent");
        svc.waitingForConsent_.store(true, std::memory_order_seq_cst);
        svc.ports_.picture.requestConsent();
        svc.waitingForConsent_.store(false, std::memory_order_seq_cst);
        host = svc.refreshSupport();
    }
    out.encoder = host.picture.encoderName;
    out.softwareEncoder = host.picture.softwareEncoder;
    if (svc.pictureSupervisor_.get().isActive()) {
        checkLivePicture(svc, host.picture, out);
    } else {
        checkPicture(svc, host.picture, out);
    }
    step(CheckStep::Sound);
    checkSound(svc, host.sound, out);
    step(CheckStep::Send);
    checkPort(svc, out);
    step(CheckStep::None);
    out.sendBufferBytes = svc.sendBufferBytes();
    svc.wake_->notify();
    if (out.ok()) {
        svc.note(LogLevel::INFO, "The check of the screen and the sound worked");
    } else {
        svc.note(LogLevel::WARN, std::string("The check of the screen and the sound failed: ") +
                                     checkStepName(out.failedStep) + ", " + out.reason + " (" +
                                     std::to_string(out.code) + ")");
    }
    return out;
}

void ScreenSelfCheckRunner::checkPicture(ScreenService& svc, const PictureSupport& support,
                                         ScreenCheck& out) {
    const bool encodes = support.screen.encoderCount != 0U;
    if (support.reason != PictureReason::None || !encodes) {
        const PictureReason why =
            support.reason != PictureReason::None ? support.reason : PictureReason::NoEncoder;
        out.fail(stepOf(why), reasonName(why), support.detail, support.code);
        return;
    }
    const HostEncoder& encoder = support.screen.encoders[0];
    out.codec = encoder.codec;
    const auto even = [](uint32_t size) { return size - size % 2U; };
    const VideoParams video{encoder.codec, even(std::min(support.screen.width, encoder.maxWidth)),
                            even(std::min(support.screen.height, encoder.maxHeight)),
                            std::max(support.screen.refreshHz, 1U)};
    const SendLimits limits = limitsFor(video, 1U, support.maxReferenceDistance);
    const auto wake = [](void* target) noexcept {
        static_cast<satellite::TimedWake*>(target)->notify();
    };
    PictureLink link(limits.maxFrameBytes, svc.ports_.picture, {wake, svc.wake_.get()});
    PictureStart checkStart;
    checkStart.video = video;
    checkStart.bitsPerSecond = limits.bitrate.startBps;
    checkStart.maxFrameBytes = limits.maxFrameBytes;
    const PictureStartResult started =
        svc.onPort([&] { return svc.ports_.picture.start(checkStart, link); });
    if (!started.started) {
        out.fail(stepOf(started.stage), reasonName(started.reason), started.detail, started.code);
        svc.failPicture(started.reason, started.detail);
        return;
    }
    const uint32_t meanEncodeUs = runPicture(svc, link, video, limits, out);
    const std::optional<PictureBreak> broke = whatBroke(link, out.frames);
    svc.onPort([&svc] { svc.ports_.picture.stop(); });
    if (broke) {
        failPictureCheck(svc, *broke, support, out);
        return;
    }
    out.captured = support.screen;
    out.meanEncodeUs = meanEncodeUs;
    svc.pictureWorks();
}

uint32_t ScreenSelfCheckRunner::runPicture(ScreenService& svc, PictureLink& link,
                                           const VideoParams& video, const SendLimits& limits,
                                           ScreenCheck& out) {
    const auto frameTime = std::chrono::microseconds(limits.bitrate.frameIntervalUs);
    const auto endsAt = ScreenClock::now() + CHECK_RUNS_FOR;
    auto nextAt = ScreenClock::now();
    uint64_t encodeUs = 0ULL;
    bool waiting = false;
    while (ScreenClock::now() < endsAt && !link.failure() &&
           !svc.stopping_.load(std::memory_order_seq_cst)) {
        if (!waiting && ScreenClock::now() >= nextAt) {
            PictureOrder order;
            order.kind = out.frames == 0U ? PictureOrderKind::Keyframe : PictureOrderKind::Again;
            order.frame = out.frames + 1U;
            order.refFrame = out.frames;
            order.bitsPerSecond = limits.bitrate.startBps;
            order.targetBytes = static_cast<uint32_t>(order.bitsPerSecond / 8ULL / video.fps);
            order.maxBytes = limits.maxFrameBytes;
            link.offer(order);
            waiting = true;
            nextAt = std::max(nextAt + frameTime, ScreenClock::now());
        }
        svc.wake_->wait(waiting ? endsAt : nextAt);
        if (link.answer() == PictureLink::Answer::None) { continue; }
        waiting = false;
        if (const PictureRing::Cell* cell = link.ring().next()) {
            encodeUs += cell->encodeUs;
            out.frames++;
            link.ring().take();
        }
    }
    return out.frames == 0U ? 0U : static_cast<uint32_t>(encodeUs / out.frames);
}

void ScreenSelfCheckRunner::checkLivePicture(ScreenService& svc, const PictureSupport& support,
                                             ScreenCheck& out) {
    const auto& picSup = svc.pictureSupervisor_.get();
    const AttachedPicture& single = picSup.singlePicture();
    if (single.stream == 0U && !picSup.multiPictures().empty()) {
        const AttachedMultiPicture& live = picSup.multiPictures().begin()->second;
        out.codec = live.video.codec;
        const auto endsAt = ScreenClock::now() + CHECK_RUNS_FOR;
        while (out.frames == 0U && ScreenClock::now() < endsAt && live.link != nullptr &&
               !live.link->failure()) {
            {
                const std::lock_guard<TrackedMutex> lock(svc.mutex_);
                if (live.isCast) {
                    if (const CastLane* lane = svc.lanes_.cast()) {
                        out.frames = static_cast<uint32_t>(
                            lane->status.framesSent.load(std::memory_order_relaxed));
                        out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
                    }
                } else if (const ScreenLane* lane = svc.lanes_.find(live.stream)) {
                    out.frames = static_cast<uint32_t>(
                        lane->status.framesSent.load(std::memory_order_relaxed));
                    out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
                }
            }
            if (out.frames == 0U) { svc.wake_->wait(ScreenClock::now() + LIVE_LOOK_EVERY); }
        }
        if (live.link != nullptr) {
            if (const std::optional<PictureBreak> broke = whatBroke(*live.link, out.frames)) {
                out.meanEncodeUs.reset();
                failPictureCheck(svc, *broke, support, out);
                return;
            }
        }
        out.captured = support.screen;
        svc.pictureWorks();
        return;
    }

    out.codec = single.video.codec;
    if (single.stream == GAMESTREAM_ATTACHMENT_ID) {
        const auto endsAt = ScreenClock::now() + CHECK_RUNS_FOR;
        while (out.frames == 0U && ScreenClock::now() < endsAt &&
               !svc.externalPictureSink_.failed()) {
            out.frames = svc.externalPictureSink_.framesSent();
            if (out.frames == 0U) { svc.wake_->wait(ScreenClock::now() + LIVE_LOOK_EVERY); }
        }
        if (svc.externalPictureSink_.failed() || out.frames == 0U) {
            failPictureCheck(svc, PictureBreak{PictureStage::Capture, "no frame came", 0}, support,
                             out);
            return;
        }
        out.captured = support.screen;
        svc.pictureWorks();
        return;
    }

    const auto endsAt = ScreenClock::now() + CHECK_RUNS_FOR;
    while (out.frames == 0U && ScreenClock::now() < endsAt && single.link != nullptr &&
           !single.link->failure()) {
        {
            const std::lock_guard<TrackedMutex> lock(svc.mutex_);
            if (single.stream == CAST_ATTACHMENT_ID) {
                if (const CastLane* lane = svc.lanes_.cast()) {
                    out.frames = static_cast<uint32_t>(
                        lane->status.framesSent.load(std::memory_order_relaxed));
                    out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
                }
            } else if (const ScreenLane* lane = svc.lanes_.find(single.stream)) {
                out.frames =
                    static_cast<uint32_t>(lane->status.framesSent.load(std::memory_order_relaxed));
                out.meanEncodeUs = lane->status.encodeUs.load(std::memory_order_relaxed);
            }
        }
        if (out.frames == 0U) { svc.wake_->wait(ScreenClock::now() + LIVE_LOOK_EVERY); }
    }
    if (single.link != nullptr) {
        if (const std::optional<PictureBreak> broke = whatBroke(*single.link, out.frames)) {
            out.meanEncodeUs.reset();
            failPictureCheck(svc, *broke, support, out);
            return;
        }
    }
    out.captured = support.screen;
    svc.pictureWorks();
}

void ScreenSelfCheckRunner::failPictureCheck(ScreenService& svc, const PictureBreak& broke,
                                             const PictureSupport& support, ScreenCheck& out) {
    PictureReason why = svc.refreshSupport().picture.reason;
    if (why == PictureReason::None) {
        why = PictureReason::GraphicsFailed;
        svc.failPicture(why, broke.words);
    }
    if (broke.stage == PictureStage::Encode) { out.captured = support.screen; }
    out.fail(stepOf(broke.stage), reasonName(why), broke.words, broke.code);
}

void ScreenSelfCheckRunner::checkSound(ScreenService& svc, const SoundSupport& support,
                                       ScreenCheck& out) {
    const auto failed = [&](SoundReason why, const std::string& words, int64_t code) {
        out.fail(CheckStep::Sound, reasonName(why), words, code);
    };
    const auto& audSup = svc.audioSupervisor_.get();
    // SAT-P0-4: never stop or restart ports_.sound while ANY stream (native, Cast,
    // AudioCaptureHub subscriber, or GameStream external audio) is actively capturing.
    if (audSup.portStarted() && svc.audioHub_.hasActiveSubscribers()) {
        if (audSup.hasSubscriber(GAMESTREAM_ATTACHMENT_ID) && svc.externalSoundSink_.failed()) {
            failed(SoundReason::CaptureFailed, "it stopped by itself", 0);
            return;
        }
        if (const std::optional<int64_t> code = svc.audioHub_.lastFailure()) {
            failed(SoundReason::CaptureFailed, "it stopped by itself", *code);
            return;
        }
        out.heard = true;
        return;
    }
    if (support.reason != SoundReason::None) {
        failed(support.reason, support.detail, support.code);
        return;
    }
    FirstSound sound(*svc.wake_);
    const SoundStartResult started = svc.onPort([&] { return svc.ports_.sound.start(sound); });
    if (!started.started) {
        svc.takeSoundAway(started.reason, started.detail);
        failed(started.reason, started.detail, started.code);
        return;
    }
    const auto endsAt = ScreenClock::now() + CHECK_HEARS_WITHIN;
    while (!sound.isOver() && ScreenClock::now() < endsAt) { svc.wake_->wait(endsAt); }
    svc.onPort([&svc] { svc.ports_.sound.stop(); });
    if (const std::optional<int64_t> code = sound.failure()) {
        svc.takeSoundAway(SoundReason::CaptureFailed, "it stopped by itself");
        failed(SoundReason::CaptureFailed, "it stopped by itself", *code);
        return;
    }
    out.heard = true;
    svc.giveSoundBack();
}

void ScreenSelfCheckRunner::checkPort(ScreenService& svc, ScreenCheck& out) {
    if (svc.trouble().stoppedResponding) {
        out.fail(CheckStep::Send, NOT_RESPONDING);
        return;
    }
    svc.bindAgainAt_.reset();
    svc.convergeLanes();
    if (svc.lanes_.running()) { return; }
    std::string error;
    const bool isFree = !svc.portTaken_.load(std::memory_order_seq_cst) && svc.onPort([&] {
        return svc.ports_.socket.open(svc.settings_.port(), error);
    });
    svc.ports_.socket.close();
    if (!isFree) { out.fail(CheckStep::Send, PORT_IN_USE, error); }
}

} // namespace satellite::screen
