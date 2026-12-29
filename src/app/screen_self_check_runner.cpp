// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_self_check_runner.h"

#include "app/supervisor_host.h"
#include "core/tracked_mutex.h"

#include <algorithm>
#include <chrono>

namespace satellite::screen {

std::optional<ScreenSelfCheckRunner::PictureBreak>
ScreenSelfCheckRunner::whatBroke(const PictureLink& link, uint32_t frames) {
    if (const std::optional<PictureLink::Failure> failure = link.failure()) {
        return PictureBreak{failure->stage, "it stopped by itself", failure->code};
    }
    if (frames != 0U) { return std::nullopt; }
    const std::optional<PictureLink::Owed> owed = link.owed(ScreenClock::now());
    return PictureBreak{owed ? owed->stage : PictureStage::Capture, "no frame came", 0};
}

ScreenCheck ScreenSelfCheckRunner::runCheck(ISelfCheckHost& host) {
    ScreenCheck out;
    host.setCheckStep(CheckStep::Capture);
    SelfCheckHostSupport sup = host.refreshHostSupport();
    if (sup.picture.reason == PictureReason::NotPermitted) {
        blockingRegion("screen.consent");
        host.setWaitingForConsent(true);
        host.picturePort().requestConsent();
        host.setWaitingForConsent(false);
        sup = host.refreshHostSupport();
    }
    out.encoder = sup.picture.encoderName;
    out.softwareEncoder = sup.picture.softwareEncoder;
    if (host.hasActivePicture()) {
        checkLivePicture(host, sup.picture, out);
    } else {
        checkPicture(host, sup.picture, out);
    }
    host.setCheckStep(CheckStep::Sound);
    checkSound(host, sup.sound, out);
    host.setCheckStep(CheckStep::Send);
    checkPort(host, out);
    host.setCheckStep(CheckStep::None);
    out.sendBufferBytes = host.sendBufferBytes();
    host.workerWake().notify();
    if (out.ok()) {
        host.log(LogLevel::INFO, "The check of the screen and the sound worked");
    } else {
        host.log(LogLevel::WARN, std::string("The check of the screen and the sound failed: ") +
                                     checkStepName(out.failedStep) + ", " + out.reason + " (" +
                                     std::to_string(out.code) + ")");
    }
    return out;
}

void ScreenSelfCheckRunner::checkPicture(ISelfCheckHost& host, const PictureSupport& support,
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
    PictureLink link(limits.maxFrameBytes, host.orderWakePort(), {wake, &host.workerWake()});

    // ERR-R4-04: when EncodePipelinePool is active (Windows), run the self-check through
    // EncodePipelinePool with temporary virtual display acquire/release on headless VDD hosts.
    if (host.hasEncodePool()) {
        constexpr uint32_t SELF_CHECK_STREAM_ID = 0xFFFFFFFEU;
        DisplayCaptureHubStart hubSpec;
        hubSpec.sourceId = "primary";
        hubSpec.kind = DisplaySourceKind::Physical;
        for (const DisplayDescriptor& d : support.displays) {
            if (!d.isVirtual && d.primary && !d.id.empty()) {
                hubSpec.sourceId = d.id;
                break;
            }
        }
        VirtualDisplayHandle tempVddHandle = INVALID_VIRTUAL_DISPLAY_HANDLE;
        IVirtualDisplayPool* const vddPool = host.virtualDisplayPool();
        const bool headlessVddHost =
            support.displays.empty() && support.virtualDisplayDriver.installed && vddPool != nullptr;
        if (headlessVddHost) {
            VirtualDisplayAcquireSpec vspec;
            vspec.mode.width = video.width > 0U ? video.width : VDISPLAY_FALLBACK_WIDTH;
            vspec.mode.height = video.height > 0U ? video.height : VDISPLAY_FALLBACK_HEIGHT;
            vspec.mode.virtualRefreshHz = video.fps > 0U ? video.fps : 60U;
            vspec.label = "Virtual Display";
            VirtualDisplayHandleInfo vinfo{};
            std::string vErr;
            tempVddHandle =
                invokeOnPort(host, [&] { return vddPool->acquire(vspec, vinfo, vErr); });
            if (tempVddHandle == INVALID_VIRTUAL_DISPLAY_HANDLE) {
                out.fail(CheckStep::Capture, reasonName(PictureReason::GraphicsFailed), vErr, 0);
                host.onPictureFailed(PictureReason::GraphicsFailed, vErr);
                return;
            }
            hubSpec.sourceId = "virtual:self-check";
            hubSpec.kind = DisplaySourceKind::Virtual;
            hubSpec.virtualLeaseId = tempVddHandle;
            hubSpec.captureDisplayId = vinfo.displayId;
        }

        EncodeProfileKey profileKey;
        profileKey.displaySourceKey = displayKeyFromId(hubSpec.sourceId);
        profileKey.codec = video.codec;
        profileKey.width = video.width;
        profileKey.height = video.height;
        profileKey.fps = video.fps;
        profileKey.hdr10 = false;
        profileKey.chroma = video.chroma;
        profileKey.bitrateBucketMbps = quantizeBitrateBucketMbps(limits.bitrate.startBps);

        ViewerDescriptor checkViewer{};
        checkViewer.displayWidth = video.width;
        checkViewer.displayHeight = video.height;
        checkViewer.displayRefreshHz = video.fps;
        std::string attachErr;
        auto& pool = host.encodePool().get();
        const AttachedPipelineInfo attached = invokeOnPort(host, [&] {
            return pool.attachStream(SELF_CHECK_STREAM_ID, hubSpec, profileKey, checkViewer, video,
                                     limits.bitrate.startBps, limits.maxFrameBytes, HdrMode::Sdr,
                                     link, attachErr);
        });
        if (attached.pipelineId == 0U) {
            if (tempVddHandle != INVALID_VIRTUAL_DISPLAY_HANDLE && vddPool != nullptr) {
                invokeOnPort(host, [&] { vddPool->release(tempVddHandle); });
            }
            out.fail(CheckStep::Encode, reasonName(PictureReason::GraphicsFailed), attachErr, 0);
            host.onPictureFailed(PictureReason::GraphicsFailed, attachErr);
            return;
        }
        const uint32_t meanEncodeUs = runPicture(host, link, video, limits, out);
        const std::optional<PictureBreak> broke = whatBroke(link, out.frames);
        invokeOnPort(host, [&] { pool.detachStream(SELF_CHECK_STREAM_ID); });
        if (tempVddHandle != INVALID_VIRTUAL_DISPLAY_HANDLE && vddPool != nullptr) {
            invokeOnPort(host, [&] { vddPool->release(tempVddHandle); });
        }
        if (broke) {
            failPictureCheck(host, *broke, support, out);
            return;
        }
        out.captured = support.screen;
        out.meanEncodeUs = meanEncodeUs;
        host.onPictureWorking();
        return;
    }

    PictureStart checkStart;
    checkStart.video = video;
    checkStart.bitsPerSecond = limits.bitrate.startBps;
    checkStart.maxFrameBytes = limits.maxFrameBytes;
    const PictureStartResult started =
        invokeOnPort(host, [&] { return host.picturePort().start(checkStart, link); });
    if (!started.started) {
        out.fail(stepOf(started.stage), reasonName(started.reason), started.detail, started.code);
        host.onPictureFailed(started.reason, started.detail);
        return;
    }
    const uint32_t meanEncodeUs = runPicture(host, link, video, limits, out);
    const std::optional<PictureBreak> broke = whatBroke(link, out.frames);
    invokeOnPort(host, [&host] { host.picturePort().stop(); });
    if (broke) {
        failPictureCheck(host, *broke, support, out);
        return;
    }
    out.captured = support.screen;
    out.meanEncodeUs = meanEncodeUs;
    host.onPictureWorking();
}

uint32_t ScreenSelfCheckRunner::runPicture(ISelfCheckHost& host, PictureLink& link,
                                           const VideoParams& video, const SendLimits& limits,
                                           ScreenCheck& out) {
    const auto frameTime = std::chrono::microseconds(limits.bitrate.frameIntervalUs);
    const auto endsAt = ScreenClock::now() + pictureDuration_;
    auto nextAt = ScreenClock::now();
    uint64_t encodeUs = 0ULL;
    bool waiting = false;
    while (ScreenClock::now() < endsAt && !link.failure() && !host.isStopping()) {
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
        host.workerWake().wait(waiting ? endsAt : nextAt);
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

void ScreenSelfCheckRunner::checkLivePicture(ISelfCheckHost& host, const PictureSupport& support,
                                             ScreenCheck& out) {
    const AttachedPicture& single = host.activeSinglePicture();
    const auto& multis = host.activeMultiPictures();
    if (single.stream == 0U && !multis.empty()) {
        const AttachedMultiPicture& live = multis.begin()->second;
        out.codec = live.video.codec;
        if (live.isExternal) {
            const auto endsAt = ScreenClock::now() + pictureDuration_;
            while (out.frames == 0U && ScreenClock::now() < endsAt &&
                   !host.externalPictureSink().failed()) {
                out.frames = host.externalPictureSink().framesSent();
                if (out.frames == 0U) {
                    host.workerWake().wait(ScreenClock::now() + livePollInterval_);
                }
            }
            if (host.externalPictureSink().failed() || out.frames == 0U) {
                failPictureCheck(host, PictureBreak{PictureStage::Capture, "no frame came", 0},
                                 support, out);
                return;
            }
            out.captured = support.screen;
            host.onPictureWorking();
            return;
        }
        const auto endsAt = ScreenClock::now() + pictureDuration_;
        while (out.frames == 0U && ScreenClock::now() < endsAt && live.link != nullptr &&
               !live.link->failure()) {
            const LivePictureProgress progress =
                host.readLivePictureProgress(live.stream, live.isCast);
            out.frames = progress.frames;
            out.meanEncodeUs = progress.meanEncodeUs;
            if (out.frames == 0U) {
                host.workerWake().wait(ScreenClock::now() + livePollInterval_);
            }
        }
        if (live.link != nullptr) {
            if (const std::optional<PictureBreak> broke = whatBroke(*live.link, out.frames)) {
                out.meanEncodeUs.reset();
                failPictureCheck(host, *broke, support, out);
                return;
            }
        }
        out.captured = support.screen;
        host.onPictureWorking();
        return;
    }

    out.codec = single.video.codec;
    if (single.stream == GAMESTREAM_ATTACHMENT_ID) {
        const auto endsAt = ScreenClock::now() + pictureDuration_;
        while (out.frames == 0U && ScreenClock::now() < endsAt &&
               !host.externalPictureSink().failed()) {
            out.frames = host.externalPictureSink().framesSent();
            if (out.frames == 0U) {
                host.workerWake().wait(ScreenClock::now() + livePollInterval_);
            }
        }
        if (host.externalPictureSink().failed() || out.frames == 0U) {
            failPictureCheck(host, PictureBreak{PictureStage::Capture, "no frame came", 0}, support,
                             out);
            return;
        }
        out.captured = support.screen;
        host.onPictureWorking();
        return;
    }

    const auto endsAt = ScreenClock::now() + pictureDuration_;
    while (out.frames == 0U && ScreenClock::now() < endsAt && single.link != nullptr &&
           !single.link->failure()) {
        const LivePictureProgress progress =
            host.readLivePictureProgress(single.stream, single.stream == CAST_ATTACHMENT_ID);
        out.frames = progress.frames;
        out.meanEncodeUs = progress.meanEncodeUs;
        if (out.frames == 0U) { host.workerWake().wait(ScreenClock::now() + livePollInterval_); }
    }
    if (single.link != nullptr) {
        if (const std::optional<PictureBreak> broke = whatBroke(*single.link, out.frames)) {
            out.meanEncodeUs.reset();
            failPictureCheck(host, *broke, support, out);
            return;
        }
    }
    out.captured = support.screen;
    host.onPictureWorking();
}

void ScreenSelfCheckRunner::failPictureCheck(ISelfCheckHost& host, const PictureBreak& broke,
                                             const PictureSupport& support, ScreenCheck& out) {
    PictureReason why = host.refreshHostSupport().picture.reason;
    if (why == PictureReason::None) {
        why = PictureReason::GraphicsFailed;
        host.onPictureFailed(why, broke.words);
    }
    if (broke.stage == PictureStage::Encode) { out.captured = support.screen; }
    out.fail(stepOf(broke.stage), reasonName(why), broke.words, broke.code);
}

void ScreenSelfCheckRunner::checkSound(ISelfCheckHost& host, const SoundSupport& support,
                                       ScreenCheck& out) {
    const auto failed = [&](SoundReason why, const std::string& words, int64_t code) {
        out.fail(CheckStep::Sound, reasonName(why), words, code);
    };
    // SAT-P0-4: never stop or restart ISoundPort while ANY stream (native, Cast,
    // AudioCaptureHub subscriber, or GameStream external audio) is actively capturing.
    if (host.hasActiveAudio()) {
        if (host.hasExternalAudioSubscriber() && host.externalSoundSink().failed()) {
            failed(SoundReason::CaptureFailed, "it stopped by itself", 0);
            return;
        }
        if (const std::optional<int64_t> code = host.audioHub().lastFailure()) {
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
    FirstSound sound(host.workerWake());
    const SoundStartResult started =
        invokeOnPort(host, [&] { return host.soundPort().start(sound); });
    if (!started.started) {
        host.onSoundTemporarilyUnavailable(started.reason, started.detail);
        failed(started.reason, started.detail, started.code);
        return;
    }
    const auto endsAt = ScreenClock::now() + soundDuration_;
    while (!sound.isOver() && ScreenClock::now() < endsAt) { host.workerWake().wait(endsAt); }
    invokeOnPort(host, [&host] { host.soundPort().stop(); });
    if (const std::optional<int64_t> code = sound.failure()) {
        host.onSoundTemporarilyUnavailable(SoundReason::CaptureFailed,
                                           "it stopped by itself");
        failed(SoundReason::CaptureFailed, "it stopped by itself", *code);
        return;
    }
    out.heard = true;
    host.onSoundRecovered();
}

void ScreenSelfCheckRunner::checkPort(ISelfCheckHost& host, ScreenCheck& out) {
    if (host.isStoppedResponding()) {
        out.fail(CheckStep::Send, NOT_RESPONDING);
        return;
    }
    if (host.ensureLanesRunningForCheck()) { return; }
    std::string error;
    const bool isFree = !host.isPortTaken() && invokeOnPort(host, [&] {
        return host.mediaSocket().open(host.configuredPort(), error);
    });
    host.mediaSocket().close();
    if (!isFree) { out.fail(CheckStep::Send, PORT_IN_USE, error); }
}

} // namespace satellite::screen
