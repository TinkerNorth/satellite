// SPDX-License-Identifier: LGPL-3.0-or-later
#if defined(__APPLE__)
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_encode_pipeline.h"

#include "adapters/screen/mac_bitstream.h"
#include "core/tracked_mutex.h"

#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <chrono>

namespace satellite::screen::macos {

namespace {

CMVideoCodecType cmCodecFor(VideoCodec codec) noexcept {
    return codec == VideoCodec::Hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
}

bool extractParameterSets(CMFormatDescriptionRef fmt, VideoCodec codec,
                          std::array<std::span<const uint8_t>, 8>& outSets, size_t& outCount,
                          uint32_t& outNalLenSize) noexcept {
    outCount = 0U;
    outNalLenSize = 4U;
    if (fmt == nullptr) return false;
    size_t paramCount = 0U;
    int nalLen = 4;
    if (codec == VideoCodec::Hevc) {
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, nullptr, nullptr,
                                                               &paramCount, &nalLen) != noErr) {
            return false;
        }
        outNalLenSize = static_cast<uint32_t>(nalLen);
        for (size_t i = 0U; i < paramCount && outCount < outSets.size(); ++i) {
            const uint8_t* ptr = nullptr;
            size_t len = 0U;
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ptr, &len, nullptr,
                                                                   nullptr) == noErr &&
                ptr != nullptr && len > 0U) {
                outSets[outCount++] = std::span<const uint8_t>(ptr, len);
            }
        }
        return outCount > 0U;
    }
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, nullptr, nullptr, &paramCount,
                                                           &nalLen) != noErr) {
        return false;
    }
    outNalLenSize = static_cast<uint32_t>(nalLen);
    for (size_t i = 0U; i < paramCount && outCount < outSets.size(); ++i) {
        const uint8_t* ptr = nullptr;
        size_t len = 0U;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ptr, &len, nullptr,
                                                               nullptr) == noErr &&
            ptr != nullptr && len > 0U) {
            outSets[outCount++] = std::span<const uint8_t>(ptr, len);
        }
    }
    return outCount > 0U;
}

} // namespace

bool MacEncodePipeline::openVtSession(std::string& errorDetail) {
    closeVtSession();
    const auto width = static_cast<int32_t>(spec_.video.width > 0U ? spec_.video.width : 1920U);
    const auto height = static_cast<int32_t>(spec_.video.height > 0U ? spec_.video.height : 1080U);
    CFMutableDictionaryRef encSpec = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (encSpec != nullptr && !spec_.allowSoftwareFallback) {
        CFDictionarySetValue(encSpec,
                             kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
                             kCFBooleanTrue);
    }
    const OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, width, height, cmCodecFor(spec_.video.codec), encSpec, nullptr,
        kCFAllocatorDefault, nullptr, nullptr, &session_);
    if (encSpec != nullptr) CFRelease(encSpec);
    if (st != noErr || session_ == nullptr) {
        errorDetail = "VTCompressionSessionCreate failed (status=" + std::to_string(st) + ").";
        return false;
    }

    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AllowFrameReordering,
                               kCFBooleanFalse);
    const auto fps = static_cast<int32_t>(spec_.video.fps > 0U ? spec_.video.fps : 60U);
    if (CFNumberRef fpsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps)) {
        (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_ExpectedFrameRate, fpsNum);
        CFRelease(fpsNum);
    }
    const auto bps = static_cast<int32_t>(std::min<uint64_t>(spec_.initialBps, 250'000'000ULL));
    if (CFNumberRef bpsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bps)) {
        (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AverageBitRate, bpsNum);
        CFRelease(bpsNum);
    }
    const OSStatus prep = VTCompressionSessionPrepareToEncodeFrames(session_);
    if (prep != noErr) {
        closeVtSession();
        errorDetail = "VTCompressionSessionPrepareToEncodeFrames failed.";
        return false;
    }
    annexBScratch_.reserve(size_t{256} * 1024U);
    return true;
}

void MacEncodePipeline::closeVtSession() noexcept {
    if (session_ != nullptr) {
        VTCompressionSessionInvalidate(session_);
        CFRelease(session_);
        session_ = nullptr;
    }
}

bool MacEncodePipeline::start(IDisplayCaptureHub& hub, const EncodePipelineStart& spec,
                              IPictureSink& sink, std::string& errorDetail) {
    stop();
    auto* macHub = static_cast<MacDisplayCaptureHub*>(hub.nativeHubPointer());
    if (macHub == nullptr) {
        errorDetail = "Incompatible capture hub for MacEncodePipeline.";
        return false;
    }
    hub_ = macHub;
    spec_ = spec;
    sink_ = &sink;
    if (!openVtSession(errorDetail)) {
        stop();
        return false;
    }
    targetBps_.store(spec.initialBps, std::memory_order_release);
    keyframeRequested_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&MacEncodePipeline::workerLoop, this);
    return true;
}

void MacEncodePipeline::stop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
    closeVtSession();
    hub_ = nullptr;
    sink_ = nullptr;
}

void MacEncodePipeline::workerLoop() {
    ScopedThreadRole role(ThreadRole::ScreenPicture);
    uint64_t lastSeq = 0ULL;
    uint64_t appliedBps = spec_.initialBps;
    int64_t ptsCounter = 0;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        uint32_t slotIdx = 0U;
        CapturedFrameMetaCopy meta;
        CVPixelBufferRef buf = nullptr;
        if (!hub_->acquireLatestSlot(lastSeq, slotIdx, meta, buf)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        const std::optional<PictureOrder> order = sink_->takeOrder(true);
        if (order && buf != nullptr) {
            const uint64_t wantBps = order->bitsPerSecond > 0U
                                         ? order->bitsPerSecond
                                         : targetBps_.load(std::memory_order_acquire);
            if (wantBps != appliedBps && wantBps > 0U) {
                const auto bps32 =
                    static_cast<int32_t>(std::min<uint64_t>(wantBps, 250'000'000ULL));
                if (CFNumberRef n =
                        CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bps32)) {
                    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AverageBitRate,
                                               n);
                    CFRelease(n);
                    appliedBps = wantBps;
                }
            }

            const bool forceKey = keyframeRequested_.exchange(false, std::memory_order_acq_rel) ||
                                  order->kind == PictureOrderKind::Keyframe;
            CFMutableDictionaryRef frameProps = nullptr;
            if (forceKey) {
                frameProps = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                       &kCFTypeDictionaryKeyCallBacks,
                                                       &kCFTypeDictionaryValueCallBacks);
                if (frameProps != nullptr) {
                    CFDictionarySetValue(frameProps, kVTEncodeFrameOptionKey_ForceKeyFrame,
                                         kCFBooleanTrue);
                }
            }

            const CMTime pts =
                CMTimeMake(ptsCounter++, static_cast<int32_t>(std::max(spec_.video.fps, 1U)));
            const auto tEncStart = std::chrono::steady_clock::now();
            const auto capturedAt = std::chrono::steady_clock::time_point(
                std::chrono::nanoseconds(meta.capturedAtSteadyNs));
            const OSStatus encSt = VTCompressionSessionEncodeFrameWithOutputHandler(
                session_, buf, pts, kCMTimeInvalid, frameProps, nullptr,
                ^(OSStatus status, VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
                  if (status != noErr) {
                      sink_->onFailed(PictureStage::Encode, status);
                      return;
                  }
                  if ((infoFlags & kVTEncodeInfo_FrameDropped) != 0U || sampleBuffer == nullptr) {
                      sink_->onLeftOut();
                      return;
                  }
                  CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
                  if (bb == nullptr) {
                      sink_->onLeftOut();
                      return;
                  }
                  char* rawPtr = nullptr;
                  size_t rawLen = 0U;
                  if (CMBlockBufferGetDataPointer(bb, 0, nullptr, &rawLen, &rawPtr) != noErr ||
                      rawPtr == nullptr || rawLen == 0U) {
                      sink_->onLeftOut();
                      return;
                  }
                  bool isKey = forceKey;
                  CFArrayRef atts =
                      CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, Boolean{0});
                  if (atts != nullptr && CFArrayGetCount(atts) > 0) {
                      auto* dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(atts, 0));
                      const auto* const notSync = static_cast<CFBooleanRef>(
                          CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync));
                      isKey = (notSync == nullptr || CFBooleanGetValue(notSync) == 0);
                  }
                  std::array<std::span<const uint8_t>, 8> psets{};
                  size_t psetCount = 0U;
                  uint32_t nalLenSize = 4U;
                  (void)extractParameterSets(CMSampleBufferGetFormatDescription(sampleBuffer),
                                             spec_.video.codec, psets, psetCount, nalLenSize);
                  const ColorProfile cp = spec_.video.hdr10 ? ColorProfile::Hdr10PqBt2020Limited
                                                            : ColorProfile::SdrBt709Limited;
                  if (convertLengthPrefixedToAnnexB(
                          spec_.video.codec,
                          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(rawPtr),
                                                   rawLen),
                          nalLenSize, std::span(psets.data(), psetCount), isKey, annexBScratch_,
                          cp)) {
                      EncodedPicture pic;
                      pic.annexB = annexBScratch_;
                      pic.frame = order->frame;
                      pic.refFrame = isKey ? 0U : order->refFrame;
                      pic.capturedAt = capturedAt;
                      pic.encodeUs = static_cast<uint32_t>(
                          std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - tEncStart)
                              .count());
                      pic.hdr10 = spec_.video.hdr10;
                      sink_->onPicture(pic);
                  }
                });
            if (frameProps != nullptr) CFRelease(frameProps);
            if (encSt == noErr) (void)VTCompressionSessionCompleteFrames(session_, pts);
        }

        if (buf != nullptr) CVPixelBufferRelease(buf);
        lastSeq = meta.seq;
        hub_->releaseSlot(slotIdx);
    }
    running_.store(false, std::memory_order_release);
}

} // namespace satellite::screen::macos

#endif
