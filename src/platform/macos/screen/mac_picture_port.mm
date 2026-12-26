// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_picture_port.h"

#include "adapters/screen/mac_bitstream.h"
#include "adapters/screen/mac_pattern.h"
#include "core/tracked_mutex.h"
#include "net/timed_wake.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace satellite::screen {

namespace {

constexpr uint32_t PATTERN_WIDTH = 1920U;
constexpr uint32_t PATTERN_HEIGHT = 1080U;
constexpr uint32_t PATTERN_FPS = 60U;
constexpr uint32_t H264_MAX_SIDE = 4096U;
constexpr uint32_t HEVC_HW_MAX_SIDE = 8192U;
constexpr uint32_t HEVC_SW_MAX_WIDTH = 4096U;
constexpr uint32_t HEVC_SW_MAX_HEIGHT = 2304U;
constexpr uint64_t MIN_ENCODER_BPS = 100'000ULL;
constexpr int64_t CAPTURE_SETUP_WAIT_SEC = 5;
constexpr int64_t CAPTURE_STOP_WAIT_SEC = 3;
constexpr size_t INITIAL_FRAME_RESERVE = size_t{512} * 1024U;
constexpr size_t MAX_PARAM_SETS = 8U;

std::string chipDisplayName() {
    std::array<char, 128> brand{};
    size_t len = brand.size();
    if (sysctlbyname("machdep.cpu.brand_string", brand.data(), &len, nullptr, 0U) == 0 &&
        len > 1U) {
        brand[std::min(len, brand.size() - 1U)] = '\0';
        return std::string(brand.data()) + " (VideoToolbox)";
    }
    return "VideoToolbox (hardware)";
}

struct DisplayGeometry {
    bool found = false;
    CGDirectDisplayID displayId = kCGNullDirectDisplay;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t refreshHz = 60U;
};

DisplayGeometry queryMainDisplayGeometry() {
    DisplayGeometry out;
    const CGDirectDisplayID mainId = CGMainDisplayID();
    if (mainId == kCGNullDirectDisplay) return out;
    CGDisplayModeRef const mode = CGDisplayCopyDisplayMode(mainId);
    if (mode == nullptr) return out;

    const auto pixelW = static_cast<uint32_t>(CGDisplayModeGetPixelWidth(mode));
    const auto pixelH = static_cast<uint32_t>(CGDisplayModeGetPixelHeight(mode));
    const double refresh = CGDisplayModeGetRefreshRate(mode);
    CGDisplayModeRelease(mode);

    if (pixelW < 2U || pixelH < 2U) return out;
    out.found = true;
    out.displayId = mainId;
    out.width = pixelW - (pixelW % 2U);
    out.height = pixelH - (pixelH % 2U);
    if (refresh > 1.0 && refresh <= 480.0) {
        out.refreshHz = static_cast<uint32_t>(std::lround(refresh));
    } else {
        out.refreshHz = 60U;
    }
    return out;
}

void fillEncoders(const MacEncoderProbe& probe, HostScreen& screen) {
    screen.encoderCount = 0U;
    const bool hasH264 = probe.usingSoftware ? probe.hasH264Software : probe.hasH264Hardware;
    const bool hasHevc = probe.usingSoftware ? probe.hasHevcSoftware : probe.hasHevcHardware;
    if (hasH264 && screen.encoderCount < HostScreen::MAX_ENCODERS) {
        screen.encoders[screen.encoderCount++] = {VideoCodec::H264, H264_MAX_SIDE, H264_MAX_SIDE};
    }
    if (hasHevc && screen.encoderCount < HostScreen::MAX_ENCODERS) {
        const uint32_t maxW = probe.usingSoftware ? HEVC_SW_MAX_WIDTH : HEVC_HW_MAX_SIDE;
        const uint32_t maxH = probe.usingSoftware ? HEVC_SW_MAX_HEIGHT : HEVC_HW_MAX_SIDE;
        screen.encoders[screen.encoderCount++] = {VideoCodec::Hevc, maxW, maxH};
    }
}

CMVideoCodecType toCmCodec(VideoCodec codec) noexcept {
    switch (codec) {
    case VideoCodec::H264:
        return kCMVideoCodecType_H264;
    case VideoCodec::Hevc:
        return kCMVideoCodecType_HEVC;
    }
    return kCMVideoCodecType_H264;
}

void setVtBool(VTCompressionSessionRef session, CFStringRef key, bool value) {
    const OSStatus ignored =
        VTSessionSetProperty(session, key, value ? kCFBooleanTrue : kCFBooleanFalse);
    if (ignored == kVTPropertyNotSupportedErr) return;
}

void setVtInt64(VTCompressionSessionRef session, CFStringRef key, int64_t value) {
    CFNumberRef const num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
    if (num == nullptr) return;
    const OSStatus ignored = VTSessionSetProperty(session, key, num);
    CFRelease(num);
    if (ignored == kVTPropertyNotSupportedErr) return;
}

void applyBitrate(VTCompressionSessionRef session, uint64_t bps, uint32_t fps) {
    const uint64_t clampedBps = std::max(bps, MIN_ENCODER_BPS);
    setVtInt64(session, kVTCompressionPropertyKey_AverageBitRate, static_cast<int64_t>(clampedBps));

    const double bytesPerSecond = static_cast<double>(clampedBps) / 8.0;
    const double safeFps = static_cast<double>(std::max(fps, 1U));
    const double bytesPerFrame = bytesPerSecond / safeFps;
    const double secondsPerFrame = 1.0 / safeFps;
    // Pure CoreFoundation allocation avoids autoreleased ObjC temporaries.
    CFNumberRef const nBytes =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &bytesPerFrame);
    CFNumberRef const nSecs =
        CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &secondsPerFrame);
    if (nBytes != nullptr && nSecs != nullptr) {
        const void* vals[2] = {nBytes, nSecs};
        CFArrayRef const limits =
            CFArrayCreate(kCFAllocatorDefault, vals, 2, &kCFTypeArrayCallBacks);
        if (limits != nullptr) {
            const OSStatus ignored =
                VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits);
            CFRelease(limits);
            if (ignored == kVTPropertyNotSupportedErr) {
                CFRelease(nBytes);
                CFRelease(nSecs);
                return;
            }
        }
    }
    if (nBytes != nullptr) CFRelease(nBytes);
    if (nSecs != nullptr) CFRelease(nSecs);
}

struct VtCallbackContext {
    VideoCodec codec = VideoCodec::H264;
    dispatch_semaphore_t doneSem = nullptr;
    std::atomic<uint64_t> activeGen{0};
    std::atomic<bool> completed{false};
    OSStatus status = noErr;
    VTEncodeInfoFlags infoFlags = 0U;
    bool isKeyframe = false;
    bool gotBytes = false;
    std::vector<uint8_t> avccScratch;
    std::vector<uint8_t> annexB;

    VtCallbackContext() : doneSem(dispatch_semaphore_create(0)) {
        avccScratch.reserve(INITIAL_FRAME_RESERVE);
        annexB.reserve(INITIAL_FRAME_RESERVE);
    }
};

bool isSampleKeyframe(CMSampleBufferRef sampleBuffer) noexcept;
bool extractEncodedSample(VideoCodec codec, CMSampleBufferRef sampleBuffer, bool isKeyframe,
                          std::vector<uint8_t>& avccScratch, std::vector<uint8_t>& annexBOut);

void vtOutputCallback(void* outputCallbackRefCon, void* sourceFrameRefCon, OSStatus status,
                      VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    auto* const ctx = static_cast<VtCallbackContext*>(outputCallbackRefCon);
    if (ctx == nullptr) return;
    const auto frameGen = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sourceFrameRefCon));
    if (frameGen == 0U || frameGen != ctx->activeGen.load(std::memory_order_acquire)) return;
    ctx->status = status;
    ctx->infoFlags = infoFlags;
    ctx->isKeyframe = false;
    ctx->gotBytes = false;
    if (status == noErr && (infoFlags & kVTEncodeInfo_FrameDropped) == 0U &&
        sampleBuffer != nullptr) {
        ctx->isKeyframe = isSampleKeyframe(sampleBuffer);
        ctx->gotBytes = extractEncodedSample(ctx->codec, sampleBuffer, ctx->isKeyframe,
                                             ctx->avccScratch, ctx->annexB);
    }
    ctx->completed.store(true, std::memory_order_release);
    dispatch_semaphore_signal(ctx->doneSem);
}

struct VtSessionHandle {
    VTCompressionSessionRef session = nullptr;
    bool usingSoftware = false;
    OSStatus lastStatus = noErr;
};

VtSessionHandle createVtSession(const PictureStart& what, MacEncoderMode mode,
                                VtCallbackContext* cbCtx) {
    VtSessionHandle out;
    if (cbCtx != nullptr) cbCtx->codec = what.video.codec;
    const CMVideoCodecType codec = toCmCodec(what.video.codec);
    const auto width = static_cast<int32_t>(what.video.width);
    const auto height = static_cast<int32_t>(what.video.height);

    NSDictionary* const srcAttrs = @{
        (__bridge NSString*)
        kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (__bridge NSString*)kCVPixelBufferWidthKey : @(width),
        (__bridge NSString*)kCVPixelBufferHeightKey : @(height),
        (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };

    if (mode == MacEncoderMode::HardwarePreferred) {
        NSDictionary* const hwSpec = @{
            (__bridge NSString*)
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder : @YES,
            (__bridge NSString*)
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES,
            (__bridge NSString*)kVTVideoEncoderSpecification_EnableLowLatencyRateControl : @YES,
        };
        out.lastStatus = VTCompressionSessionCreate(
            kCFAllocatorDefault, width, height, codec, (__bridge CFDictionaryRef)hwSpec,
            (__bridge CFDictionaryRef)srcAttrs, kCFAllocatorDefault, vtOutputCallback, cbCtx,
            &out.session);
        if (out.lastStatus == noErr && out.session != nullptr) {
            out.usingSoftware = false;
        } else {
            out.session = nullptr;
        }
    }

    if (out.session == nullptr) {
        NSDictionary* const swSpec = @{
            (__bridge NSString*)
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @NO,
            (__bridge NSString*)
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder : @NO,
        };
        out.lastStatus = VTCompressionSessionCreate(
            kCFAllocatorDefault, width, height, codec, (__bridge CFDictionaryRef)swSpec,
            (__bridge CFDictionaryRef)srcAttrs, kCFAllocatorDefault, vtOutputCallback, cbCtx,
            &out.session);
        if (out.lastStatus != noErr || out.session == nullptr) {
            out.session = nullptr;
            return out;
        }
        out.usingSoftware = true;
    }

    setVtBool(out.session, kVTCompressionPropertyKey_RealTime, true);
    setVtBool(out.session, kVTCompressionPropertyKey_AllowFrameReordering, false);
    setVtBool(out.session, kVTCompressionPropertyKey_AllowTemporalCompression, true);
    setVtBool(out.session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, true);
    setVtInt64(out.session, kVTCompressionPropertyKey_MaxKeyFrameInterval, 0);
    setVtInt64(out.session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0);
    setVtInt64(out.session, kVTCompressionPropertyKey_ExpectedFrameRate,
               static_cast<int64_t>(std::max(what.video.fps, 1U)));

    const OSStatus p1 = VTSessionSetProperty(out.session, kVTCompressionPropertyKey_ColorPrimaries,
                                             kCVImageBufferColorPrimaries_ITU_R_709_2);
    const OSStatus p2 =
        VTSessionSetProperty(out.session, kVTCompressionPropertyKey_TransferFunction,
                             kCVImageBufferTransferFunction_ITU_R_709_2);
    const OSStatus p3 = VTSessionSetProperty(out.session, kVTCompressionPropertyKey_YCbCrMatrix,
                                             kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    if (p1 == kVTPropertyNotSupportedErr && p2 == kVTPropertyNotSupportedErr &&
        p3 == kVTPropertyNotSupportedErr) {
        // Software encoders may omit color property overrides; stream still encodes NV12 BT.709.
    }

    if (what.video.codec == VideoCodec::H264) {
        const OSStatus profSt =
            VTSessionSetProperty(out.session, kVTCompressionPropertyKey_ProfileLevel,
                                 kVTProfileLevel_H264_High_AutoLevel);
        const OSStatus entSt = VTSessionSetProperty(
            out.session, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC);
        if (profSt == kVTPropertyNotSupportedErr && entSt == kVTPropertyNotSupportedErr) {}
    } else {
        const OSStatus profSt =
            VTSessionSetProperty(out.session, kVTCompressionPropertyKey_ProfileLevel,
                                 kVTProfileLevel_HEVC_Main_AutoLevel);
        if (profSt == kVTPropertyNotSupportedErr) {}
    }

    applyBitrate(out.session, what.bitsPerSecond, what.video.fps);
    out.lastStatus = VTCompressionSessionPrepareToEncodeFrames(out.session);
    if (out.lastStatus != noErr) {
        VTCompressionSessionInvalidate(out.session);
        CFRelease(out.session);
        out.session = nullptr;
    }
    return out;
}

CVPixelBufferPoolRef createPatternPool(uint32_t width, uint32_t height) {
    NSDictionary* const poolAttrs = @{
        (__bridge NSString*)kCVPixelBufferPoolMinimumBufferCountKey : @4,
    };
    NSDictionary* const pbAttrs = @{
        (__bridge NSString*)
        kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (__bridge NSString*)kCVPixelBufferWidthKey : @(width),
        (__bridge NSString*)kCVPixelBufferHeightKey : @(height),
        (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    CVPixelBufferPoolRef pool = nullptr;
    const CVReturn st =
        CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                (__bridge CFDictionaryRef)pbAttrs, &pool);
    return st == kCVReturnSuccess ? pool : nullptr;
}

CVPixelBufferRef renderPooledPatternFrame(CVPixelBufferPoolRef pool,
                                          const PatternRenderParams& params) {
    if (pool == nullptr) return nullptr;
    CVPixelBufferRef pb = nullptr;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess ||
        pb == nullptr) {
        return nullptr;
    }
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                          kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                          kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);

    if (CVPixelBufferLockBaseAddress(pb, 0U) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return nullptr;
    }
    Nv12Surface surface;
    surface.yPlane = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0U));
    surface.yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0U);
    surface.uvPlane = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1U));
    surface.uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1U);
    const bool rendered = renderPatternNv12(params, surface);
    CVPixelBufferUnlockBaseAddress(pb, 0U);
    if (!rendered) {
        CVPixelBufferRelease(pb);
        return nullptr;
    }
    return pb;
}

// Lock-free 3-slot atomic triple buffer between SCStream serial captureQueue
// (single producer) and encodeThread (single consumer). Zero mutexes, zero
// weak_ptr::lock() refcount contention per frame.
struct FrameMailbox {
    static constexpr uint8_t FRESH_BIT = 0x80U;
    static constexpr uint8_t INDEX_MASK = 0x03U;

    struct Slot {
        CVPixelBufferRef buffer = nullptr;
        std::chrono::steady_clock::time_point capturedAt{};
    };

    std::array<Slot, 3> slots{};
    uint8_t writeIdx = 0U;             // producer-only (captureQueue)
    uint8_t readIdx = 2U;              // consumer-only (encodeThread)
    std::atomic<uint8_t> readyIdx{1U}; // shared swap slot + FRESH_BIT
    std::atomic<bool> blocked{false};
    std::atomic<bool> captureFailed{false};
    std::atomic<int64_t> captureErrorCode{0};
    satellite::TimedWake* wake = nullptr;

    void publish(CVPixelBufferRef image, std::chrono::steady_clock::time_point at) noexcept {
        Slot& slot = slots[writeIdx];
        if (slot.buffer != nullptr) CVPixelBufferRelease(slot.buffer);
        slot.buffer = image;
        slot.capturedAt = at;
        const uint8_t prev = readyIdx.exchange(static_cast<uint8_t>(writeIdx | FRESH_BIT),
                                               std::memory_order_acq_rel);
        writeIdx = static_cast<uint8_t>(prev & INDEX_MASK);
    }

    bool consume(CVPixelBufferRef& outBuffer,
                 std::chrono::steady_clock::time_point& outAt) noexcept {
        const uint8_t cur = readyIdx.load(std::memory_order_acquire);
        if ((cur & FRESH_BIT) == 0U) return false;
        const uint8_t prev = readyIdx.exchange(readIdx, std::memory_order_acq_rel);
        readIdx = static_cast<uint8_t>(prev & INDEX_MASK);
        Slot& slot = slots[readIdx];
        outBuffer = slot.buffer;
        outAt = slot.capturedAt;
        return outBuffer != nullptr;
    }

    ~FrameMailbox() {
        for (Slot& slot : slots) {
            if (slot.buffer != nullptr) {
                CVPixelBufferRelease(slot.buffer);
                slot.buffer = nullptr;
            }
        }
    }
};

bool isSampleKeyframe(CMSampleBufferRef sampleBuffer) noexcept {
    CFArrayRef const attachments =
        CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, Boolean{0});
    if (attachments == nullptr || CFArrayGetCount(attachments) == 0) return true;
    const auto* const dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
    if (dict == nullptr) return true;
    const auto* const notSync =
        static_cast<CFBooleanRef>(CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync));
    return notSync == nullptr || CFBooleanGetValue(notSync) == 0;
}

bool extractEncodedSample(VideoCodec codec, CMSampleBufferRef sampleBuffer, bool isKeyframe,
                          std::vector<uint8_t>& avccScratch, std::vector<uint8_t>& annexBOut) {
    CMFormatDescriptionRef const fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
    CMBlockBufferRef const block = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (fmt == nullptr || block == nullptr) return false;

    int nalLenSize = 4;
    std::array<std::span<const uint8_t>, MAX_PARAM_SETS> params{};
    size_t paramCount = 0U;

    if (codec == VideoCodec::H264) {
        size_t totalParams = 0U;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                fmt, 0U, nullptr, nullptr, &totalParams, &nalLenSize) == noErr) {
            const size_t limit = std::min(totalParams, MAX_PARAM_SETS);
            for (size_t i = 0U; i < limit; ++i) {
                const uint8_t* ptr = nullptr;
                size_t len = 0U;
                if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ptr, &len, nullptr,
                                                                       nullptr) == noErr &&
                    ptr != nullptr && len > 0U) {
                    params[paramCount++] = {ptr, len};
                }
            }
        }
    } else {
        size_t totalParams = 0U;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                fmt, 0U, nullptr, nullptr, &totalParams, &nalLenSize) == noErr) {
            const size_t limit = std::min(totalParams, MAX_PARAM_SETS);
            for (size_t i = 0U; i < limit; ++i) {
                const uint8_t* ptr = nullptr;
                size_t len = 0U;
                if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ptr, &len, nullptr,
                                                                       nullptr) == noErr &&
                    ptr != nullptr && len > 0U) {
                    params[paramCount++] = {ptr, len};
                }
            }
        }
    }

    const size_t dataLen = CMBlockBufferGetDataLength(block);
    if (dataLen == 0U) return false;
    avccScratch.resize(dataLen);
    if (CMBlockBufferCopyDataBytes(block, 0U, dataLen, avccScratch.data()) != kCMBlockBufferNoErr) {
        return false;
    }

    return convertLengthPrefixedToAnnexB(
        codec, avccScratch, static_cast<uint32_t>(nalLenSize),
        std::span<const std::span<const uint8_t>>(params.data(), paramCount), isKeyframe,
        annexBOut);
}

uint64_t effectiveOrderBitrate(const PictureOrder& order, uint32_t fps,
                               uint64_t currentBps) noexcept {
    if (order.kind == PictureOrderKind::Again) return currentBps;
    uint64_t desired = (order.bitsPerSecond > 0ULL) ? order.bitsPerSecond : currentBps;
    if (order.targetBytes > 0U) {
        const uint64_t targetBps = uint64_t{order.targetBytes} * 8ULL * std::max(fps, 1U);
        desired = (desired > 0ULL) ? std::min(desired, targetBps) : targetBps;
    }
    return std::max(desired, MIN_ENCODER_BPS);
}

bool bitrateChangedSignificantly(uint64_t oldBps, uint64_t newBps) noexcept {
    if (oldBps == 0ULL) return true;
    const uint64_t diff = (oldBps > newBps) ? (oldBps - newBps) : (newBps - oldBps);
    return diff * 50ULL >= oldBps; // >= 2%
}

} // namespace

} // namespace satellite::screen

@interface SatelliteMacStreamDelegate : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithMailbox:(std::shared_ptr<satellite::screen::FrameMailbox>)mailbox;
@end

@implementation SatelliteMacStreamDelegate {
    std::shared_ptr<satellite::screen::FrameMailbox> mailbox_;
}

- (instancetype)initWithMailbox:(std::shared_ptr<satellite::screen::FrameMailbox>)mailbox {
    self = [super init];
    if (self != nil) mailbox_ = std::move(mailbox);
    return self;
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    @autoreleasepool {
        if (stream == nil || type != SCStreamOutputTypeScreen || sampleBuffer == nullptr) return;
        satellite::screen::FrameMailbox* const box = mailbox_.get();
        if (box == nullptr) return;

        CFArrayRef const attachments =
            CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, Boolean{0});
        SCFrameStatus status = SCFrameStatusComplete;
        if (attachments != nullptr && CFArrayGetCount(attachments) > 0) {
            auto* const info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
            NSNumber* const rawStatus = info[SCStreamFrameInfoStatus];
            if (rawStatus != nil) status = static_cast<SCFrameStatus>([rawStatus integerValue]);
        }

        if (status == SCFrameStatusSuspended) {
            box->blocked.store(true, std::memory_order_release);
            if (box->wake != nullptr) box->wake->notify();
            return;
        }
        if (status != SCFrameStatusComplete && status != SCFrameStatusStarted) return;

        CVImageBufferRef const image = CMSampleBufferGetImageBuffer(sampleBuffer);
        if (image == nullptr) return;
        CVPixelBufferRetain(image);
        box->publish(image, std::chrono::steady_clock::now());
        box->blocked.store(false, std::memory_order_release);
        if (box->wake != nullptr) box->wake->notify();
    }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    @autoreleasepool {
        if (stream == nil || error == nil) return;
        satellite::screen::FrameMailbox* const box = mailbox_.get();
        if (box == nullptr) return;
        box->captureErrorCode.store(static_cast<int64_t>(error.code), std::memory_order_relaxed);
        box->captureFailed.store(true, std::memory_order_release);
        if (box->wake != nullptr) box->wake->notify();
    }
}

@end

namespace satellite::screen {

MacEncoderProbe probeMacVideoEncoders(MacEncoderMode mode) {
    MacEncoderProbe probe;
    CFArrayRef list = nullptr;
    if (VTCopyVideoEncoderList(nullptr, &list) == noErr && list != nullptr) {
        const CFIndex count = CFArrayGetCount(list);
        for (CFIndex i = 0; i < count; ++i) {
            const auto* const entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
            if (entry == nullptr) continue;
            const auto* const codecNum = static_cast<CFNumberRef>(
                CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType));
            uint32_t codecType = 0U;
            if (codecNum == nullptr ||
                CFNumberGetValue(codecNum, kCFNumberSInt32Type, &codecType) == 0) {
                continue;
            }
            const auto* const hwFlag = static_cast<CFBooleanRef>(
                CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated));
            const bool isHw = hwFlag != nullptr && CFBooleanGetValue(hwFlag) != 0;
            if (codecType == kCMVideoCodecType_H264) {
                if (isHw) {
                    probe.hasH264Hardware = true;
                } else {
                    probe.hasH264Software = true;
                }
            } else if (codecType == kCMVideoCodecType_HEVC) {
                if (isHw) {
                    probe.hasHevcHardware = true;
                } else {
                    probe.hasHevcSoftware = true;
                }
            }
        }
        CFRelease(list);
    }

    const bool hasAnyHw = probe.hasH264Hardware || probe.hasHevcHardware;
    const bool hasAnySw = probe.hasH264Software || probe.hasHevcSoftware;
    if (mode == MacEncoderMode::HardwarePreferred && hasAnyHw) {
        probe.usingSoftware = false;
        probe.encoderName = chipDisplayName();
    } else if (hasAnySw) {
        probe.usingSoftware = true;
        probe.encoderName = "VideoToolbox (software)";
    }
    return probe;
}

bool preflightMacScreenCaptureAccess() noexcept { return CGPreflightScreenCaptureAccess(); }

struct MacPicturePort::Impl {
    const MacPictureSource source;
    const MacEncoderMode encoderMode;

    std::mutex callbackMutex;
    std::function<void()> changed;
    bool displayCallbackRegistered = false;

    std::shared_ptr<satellite::TimedWake> wake = std::make_shared<satellite::TimedWake>();
    std::atomic<bool> stopping{false};
    std::atomic<bool> still{false};

    // Active pipeline state (owned by control calls and encodeThread while running).
    std::shared_ptr<FrameMailbox> mailbox;
    SCStream* stream = nil;
    SatelliteMacStreamDelegate* streamDelegate = nil;
    dispatch_queue_t captureQueue = nullptr;
    std::unique_ptr<VtCallbackContext> vtCtx;
    VTCompressionSessionRef vtSession = nullptr;
    bool vtUsingSoftware = false;
    CVPixelBufferPoolRef patternPool = nullptr;
    std::thread encodeThread;
    PictureStart activeStart;

    Impl(MacPictureSource src, MacEncoderMode mode) : source(src), encoderMode(mode) {}

    void signalChanged() {
        std::function<void()> cb;
        {
            const std::lock_guard<std::mutex> lock(callbackMutex);
            cb = changed;
        }
        if (cb) cb();
    }

    static void onDisplayReconfigured(CGDirectDisplayID /*display*/,
                                      CGDisplayChangeSummaryFlags flags, void* userInfo) {
        if ((flags & kCGDisplayBeginConfigurationFlag) != 0U) return;
        constexpr CGDisplayChangeSummaryFlags RELEVANT =
            kCGDisplayDesktopShapeChangedFlag | kCGDisplayAddFlag | kCGDisplayRemoveFlag |
            kCGDisplayEnabledFlag | kCGDisplayDisabledFlag | kCGDisplaySetMainFlag |
            kCGDisplaySetModeFlag;
        if ((flags & RELEVANT) == 0U) return;
        auto* const self = static_cast<Impl*>(userInfo);
        if (self != nullptr) self->signalChanged();
    }

    void unregisterDisplayCallback() {
        if (!displayCallbackRegistered) return;
        CGDisplayRemoveReconfigurationCallback(onDisplayReconfigured, this);
        displayCallbackRegistered = false;
    }

    void stopPipeline() {
        stopping.store(true, std::memory_order_release);
        wake->notify();
        if (encodeThread.joinable()) encodeThread.join();

        @autoreleasepool {
            if (stream != nil) {
                SCStream* const activeStream = stream;
                stream = nil;
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                [activeStream stopCaptureWithCompletionHandler:^(NSError* /*err*/) {
                  dispatch_semaphore_signal(sem);
                }];
                const dispatch_time_t limit =
                    dispatch_time(DISPATCH_TIME_NOW, CAPTURE_STOP_WAIT_SEC * NSEC_PER_SEC);
                const long waited = dispatch_semaphore_wait(sem, limit);
                if (waited != 0) {}
                streamDelegate = nil;
            }
        }
        if (captureQueue != nullptr) { dispatch_sync(captureQueue, ^{}); }

        if (vtSession != nullptr) {
            if (vtCtx) vtCtx->activeGen.store(0U, std::memory_order_release);
            VTCompressionSessionInvalidate(vtSession);
            CFRelease(vtSession);
            vtSession = nullptr;
        }
        vtCtx.reset();
        if (patternPool != nullptr) {
            CVPixelBufferPoolRelease(patternPool);
            patternPool = nullptr;
        }
        mailbox.reset();
    }

    PictureStartResult startDisplayCapture(const PictureStart& what) {
        @autoreleasepool {
            if (!preflightMacScreenCaptureAccess()) {
                return {false, PictureStage::Capture, PictureReason::NotPermitted,
                        "screen recording permission not granted", 0};
            }

            const CGDirectDisplayID mainDisplayId = CGMainDisplayID();
            if (mainDisplayId == kCGNullDirectDisplay) {
                return {false, PictureStage::Capture, PictureReason::NoDisplay,
                        "no active display found", 0};
            }

            __block SCShareableContent* content = nil;
            __block NSError* contentError = nil;
            dispatch_semaphore_t contentSem = dispatch_semaphore_create(0);
            [SCShareableContent
                getShareableContentExcludingDesktopWindows:NO
                                       onScreenWindowsOnly:YES
                                         completionHandler:^(SCShareableContent* found,
                                                             NSError* err) {
                                           content = found;
                                           contentError = err;
                                           dispatch_semaphore_signal(contentSem);
                                         }];
            const dispatch_time_t contentDeadline =
                dispatch_time(DISPATCH_TIME_NOW, CAPTURE_SETUP_WAIT_SEC * NSEC_PER_SEC);
            if (dispatch_semaphore_wait(contentSem, contentDeadline) != 0) {
                return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                        "ScreenCaptureKit shareable content timed out", 0};
            }
            if (contentError != nil || content == nil) {
                const int64_t errCode =
                    contentError != nil ? static_cast<int64_t>(contentError.code) : 0;
                const PictureReason reason = preflightMacScreenCaptureAccess()
                                                 ? PictureReason::GraphicsFailed
                                                 : PictureReason::NotPermitted;
                return {false, PictureStage::Capture, reason,
                        "ScreenCaptureKit shareable content failed", errCode};
            }

            SCDisplay* targetDisplay = nil;
            for (SCDisplay* disp in content.displays) {
                if (disp.displayID == mainDisplayId) {
                    targetDisplay = disp;
                    break;
                }
            }
            if (targetDisplay == nil && content.displays.count > 0U) {
                targetDisplay = content.displays.firstObject;
            }
            if (targetDisplay == nil) {
                return {false, PictureStage::Capture, PictureReason::NoDisplay,
                        "no shareable display found", 0};
            }

            SCContentFilter* const filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay
                                                                    excludingWindows:@[]];
            SCStreamConfiguration* const cfg = [[SCStreamConfiguration alloc] init];
            cfg.width = what.video.width;
            cfg.height = what.video.height;
            cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            cfg.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2;
            cfg.colorSpaceName = kCGColorSpaceITUR_709;
            cfg.showsCursor = YES;
            cfg.scalesToFit = YES;
            cfg.queueDepth = 2;
            cfg.minimumFrameInterval =
                CMTimeMake(1, static_cast<int32_t>(std::max(what.video.fps, 1U)));
            cfg.capturesAudio = NO;
            if (@available(macOS 15.0, *)) { cfg.captureDynamicRange = SCCaptureDynamicRangeSDR; }

            auto box = std::make_shared<FrameMailbox>();
            box->wake = wake.get();
            SatelliteMacStreamDelegate* const delegate =
                [[SatelliteMacStreamDelegate alloc] initWithMailbox:box];
            SCStream* const scStream = [[SCStream alloc] initWithFilter:filter
                                                          configuration:cfg
                                                               delegate:delegate];
            if (captureQueue == nullptr) {
                captureQueue = dispatch_queue_create("com.tinkernorth.satellite.screen.capture",
                                                     DISPATCH_QUEUE_SERIAL);
            }
            NSError* addError = nil;
            if ([scStream addStreamOutput:delegate
                                     type:SCStreamOutputTypeScreen
                       sampleHandlerQueue:captureQueue
                                    error:&addError] == NO) {
                const int64_t code = addError != nil ? static_cast<int64_t>(addError.code) : 0;
                return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                        "SCStream addStreamOutput failed", code};
            }

            __block NSError* startError = nil;
            dispatch_semaphore_t startSem = dispatch_semaphore_create(0);
            [scStream startCaptureWithCompletionHandler:^(NSError* err) {
              startError = err;
              dispatch_semaphore_signal(startSem);
            }];
            const dispatch_time_t startDeadline =
                dispatch_time(DISPATCH_TIME_NOW, CAPTURE_SETUP_WAIT_SEC * NSEC_PER_SEC);
            if (dispatch_semaphore_wait(startSem, startDeadline) != 0) {
                [scStream stopCaptureWithCompletionHandler:^(NSError* /*err*/){}];
                return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                        "SCStream startCapture timed out", 0};
            }
            if (startError != nil) {
                return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                        "SCStream startCapture failed", static_cast<int64_t>(startError.code)};
            }

            mailbox = std::move(box);
            streamDelegate = delegate;
            stream = scStream;
            return {true, PictureStage::Capture, PictureReason::None, {}, 0};
        }
    }

    void runEncodeLoop(const PictureStart& what, IPictureSink* sink) {
        const ScopedThreadRole role(ThreadRole::ScreenPicture);
        using Clock = std::chrono::steady_clock;
        const uint32_t fps = std::max(what.video.fps, 1U);
        const auto interval = std::chrono::nanoseconds(1'000'000'000ULL / fps);

        // Pre-create keyframe frame-properties dictionary once for the whole session.
        const void* kfKey = kVTEncodeFrameOptionKey_ForceKeyFrame;
        const void* kfVal = kCFBooleanTrue;
        CFDictionaryRef const forceKeyFrameDict =
            CFDictionaryCreate(kCFAllocatorDefault, &kfKey, &kfVal, 1,
                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

        CVPixelBufferRef lastBuffer = nullptr;
        bool lastBufferOwned = false; // true in Pattern mode; false when borrowed from mailbox slot
        Clock::time_point lastCapturedAt = Clock::now();
        bool fresh = false;
        bool lastBlocked = false;
        uint64_t currentBps = what.bitsPerSecond;
        int64_t encodedSeq = 0;
        uint64_t frameGen = 0U;

        // Pattern mode state: render frame 1 immediately so the opening keyframe answers fast.
        const Clock::time_point patternStart = Clock::now();
        Clock::time_point nextPatternAt = patternStart + interval;
        uint64_t patternIndex = 0ULL;
        if (source == MacPictureSource::Pattern) {
            ++patternIndex;
            lastBuffer = renderPooledPatternFrame(
                patternPool, {what.video.width, what.video.height, patternIndex, 0ULL, fps});
            lastBufferOwned = (lastBuffer != nullptr);
            lastCapturedAt = patternStart;
            fresh = (lastBuffer != nullptr);
        }

        while (!stopping.load(std::memory_order_acquire)) {
            @autoreleasepool {
                if (source == MacPictureSource::Pattern) {
                    const auto now = Clock::now();
                    if (!fresh && now >= nextPatternAt) {
                        if (!still.load(std::memory_order_acquire)) {
                            ++patternIndex;
                            const auto elapsedMs = static_cast<uint64_t>(
                                std::chrono::duration_cast<std::chrono::milliseconds>(now -
                                                                                      patternStart)
                                    .count());
                            CVPixelBufferRef const nextBuf = renderPooledPatternFrame(
                                patternPool, {what.video.width, what.video.height, patternIndex,
                                              elapsedMs, fps});
                            if (nextBuf != nullptr) {
                                if (lastBuffer != nullptr && lastBufferOwned) {
                                    CVPixelBufferRelease(lastBuffer);
                                }
                                lastBuffer = nextBuf;
                                lastBufferOwned = true;
                                lastCapturedAt = now;
                                fresh = true;
                            }
                        }
                        nextPatternAt = std::max(nextPatternAt + interval, now);
                    }
                } else if (mailbox) {
                    if (mailbox->captureFailed.load(std::memory_order_acquire)) {
                        sink->onFailed(PictureStage::Capture,
                                       mailbox->captureErrorCode.load(std::memory_order_relaxed));
                        break;
                    }
                    const bool blocked = mailbox->blocked.load(std::memory_order_acquire);
                    if (blocked != lastBlocked) {
                        lastBlocked = blocked;
                        sink->onBlocked(blocked);
                    }
                    CVPixelBufferRef incoming = nullptr;
                    Clock::time_point incomingAt{};
                    if (mailbox->consume(incoming, incomingAt)) {
                        lastBuffer = incoming;
                        lastBufferOwned = false;
                        lastCapturedAt = incomingAt;
                        fresh = true;
                    }
                }

                const std::optional<PictureOrder> order =
                    (!lastBlocked && lastBuffer != nullptr) ? sink->takeOrder(fresh) : std::nullopt;
                if (order) {
                    if (order->kind == PictureOrderKind::Repair) {
                        sink->onCannot();
                        continue;
                    }

                    const uint64_t desiredBps = effectiveOrderBitrate(*order, fps, currentBps);
                    if (bitrateChangedSignificantly(currentBps, desiredBps)) {
                        applyBitrate(vtSession, desiredBps, fps);
                        currentBps = desiredBps;
                    }

                    const auto encodeStart = Clock::now();
                    const auto captureWaitUs = static_cast<uint32_t>(
                        std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(
                                                 encodeStart - lastCapturedAt)
                                                 .count()));
                    bool forceKeyframe = (order->kind == PictureOrderKind::Keyframe);
                    bool fatalEncodeError = false;
                    bool frameDropped = false;
                    bool frameKeyframe = false;
                    bool frameGotBytes = false;

                    for (int attempt = 0; attempt < 2; ++attempt) {
                        const CMTime pts = CMTimeMake(encodedSeq++, static_cast<int32_t>(fps));
                        const CMTime dur = CMTimeMake(1, static_cast<int32_t>(fps));
                        const uint64_t gen = ++frameGen;
                        // Drain any stale semaphore token before arming activeGen.
                        while (dispatch_semaphore_wait(vtCtx->doneSem, DISPATCH_TIME_NOW) == 0) {}
                        vtCtx->completed.store(false, std::memory_order_relaxed);
                        vtCtx->status = noErr;
                        vtCtx->infoFlags = 0U;
                        vtCtx->isKeyframe = false;
                        vtCtx->gotBytes = false;
                        vtCtx->activeGen.store(gen, std::memory_order_release);

                        VTEncodeInfoFlags submitFlags = 0U;
                        const OSStatus submitStatus = VTCompressionSessionEncodeFrame(
                            vtSession, lastBuffer, pts, dur,
                            forceKeyframe ? forceKeyFrameDict : nullptr,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(gen)), &submitFlags);

                        OSStatus completeStatus = noErr;
                        OSStatus cbStatus = noErr;
                        VTEncodeInfoFlags cbInfo = 0U;
                        bool cbCompleted = false;

                        if (submitStatus == noErr) {
                            const auto wait500ms = []() {
                                return dispatch_time(DISPATCH_TIME_NOW, 500LL * NSEC_PER_MSEC);
                            };
                            if (vtUsingSoftware) {
                                completeStatus = VTCompressionSessionCompleteFrames(vtSession, pts);
                                if (!vtCtx->completed.load(std::memory_order_acquire)) {
                                    static_cast<void>(
                                        dispatch_semaphore_wait(vtCtx->doneSem, wait500ms()));
                                }
                            } else {
                                if (!vtCtx->completed.load(std::memory_order_acquire) &&
                                    dispatch_semaphore_wait(vtCtx->doneSem, wait500ms()) != 0) {
                                    completeStatus =
                                        VTCompressionSessionCompleteFrames(vtSession, pts);
                                    if (!vtCtx->completed.load(std::memory_order_acquire)) {
                                        static_cast<void>(
                                            dispatch_semaphore_wait(vtCtx->doneSem, wait500ms()));
                                    }
                                }
                            }
                            // Disarm activeGen before reading results so a late callback after
                            // timeout cannot race with the next frame.
                            vtCtx->activeGen.store(0U, std::memory_order_release);
                            cbCompleted = vtCtx->completed.load(std::memory_order_acquire);
                            cbStatus = vtCtx->status;
                            cbInfo = vtCtx->infoFlags;
                            frameKeyframe = vtCtx->isKeyframe;
                            frameGotBytes = vtCtx->gotBytes;
                        } else {
                            vtCtx->activeGen.store(0U, std::memory_order_release);
                        }

                        const OSStatus err = (submitStatus != noErr)     ? submitStatus
                                             : (completeStatus != noErr) ? completeStatus
                                             : (cbStatus != noErr)       ? cbStatus
                                                                         : noErr;
                        if (err == kVTInvalidSessionErr && attempt == 0) {
                            if (vtSession != nullptr) {
                                VTCompressionSessionInvalidate(vtSession);
                                CFRelease(vtSession);
                                vtSession = nullptr;
                            }
                            const VtSessionHandle rebuilt =
                                createVtSession(what, encoderMode, vtCtx.get());
                            if (rebuilt.session != nullptr) {
                                vtSession = rebuilt.session;
                                vtUsingSoftware = rebuilt.usingSoftware;
                                currentBps = what.bitsPerSecond;
                                applyBitrate(vtSession, desiredBps, fps);
                                currentBps = desiredBps;
                                forceKeyframe = true;
                                continue;
                            }
                            sink->onFailed(PictureStage::Encode, rebuilt.lastStatus != noErr
                                                                     ? rebuilt.lastStatus
                                                                     : kVTInvalidSessionErr);
                            fatalEncodeError = true;
                            break;
                        }
                        if (err != noErr) {
                            sink->onFailed(PictureStage::Encode, err);
                            fatalEncodeError = true;
                            break;
                        }
                        if (!cbCompleted) {
                            sink->onFailed(PictureStage::Encode, kVTInvalidSessionErr);
                            fatalEncodeError = true;
                            break;
                        }
                        frameDropped = (cbInfo & kVTEncodeInfo_FrameDropped) != 0U;
                        break;
                    }

                    if (fatalEncodeError) break;

                    if (frameDropped) {
                        sink->onLeftOut();
                        fresh = false;
                        continue;
                    }

                    const auto encodeUs =
                        static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                  Clock::now() - encodeStart)
                                                  .count());
                    EncodedPicture pic;
                    pic.annexB = frameGotBytes ? std::span<const uint8_t>(vtCtx->annexB)
                                               : std::span<const uint8_t>{};
                    pic.frame = order->frame;
                    pic.refFrame = frameKeyframe ? 0U : order->refFrame;
                    pic.capturedAt = lastCapturedAt;
                    pic.captureWaitUs = captureWaitUs;
                    pic.encodeUs = encodeUs;
                    pic.hdr10 = what.video.hdr10;
                    sink->onPicture(pic);
                    fresh = false;
                    continue;
                }

                if (source == MacPictureSource::Pattern && !fresh &&
                    !still.load(std::memory_order_acquire)) {
                    wake->wait(nextPatternAt);
                } else {
                    wake->wait(std::nullopt);
                }
            }
        }

        if (forceKeyFrameDict != nullptr) CFRelease(forceKeyFrameDict);
        if (lastBuffer != nullptr && lastBufferOwned) {
            CVPixelBufferRelease(lastBuffer);
            lastBuffer = nullptr;
        }
    }
};

MacPicturePort::MacPicturePort(MacPictureSource source, MacEncoderMode encoderMode)
    : impl_(std::make_shared<Impl>(source, encoderMode)) {}

MacPicturePort::~MacPicturePort() {
    impl_->unregisterDisplayCallback();
    impl_->stopPipeline();
}

PictureSupport MacPicturePort::support() {
    PictureSupport out;
    out.maxReferenceDistance = 1U;

    const MacEncoderProbe probe = probeMacVideoEncoders(impl_->encoderMode);
    fillEncoders(probe, out.screen);
    out.encoderName = probe.encoderName;
    out.softwareEncoder = probe.usingSoftware;
    if (out.screen.encoderCount == 0U) {
        out.reason = PictureReason::NoEncoder;
        out.detail = "no VideoToolbox H.264 or HEVC encoder found";
        return out;
    }

    if (impl_->source == MacPictureSource::Pattern) {
        out.reason = PictureReason::None;
        out.screen.width = PATTERN_WIDTH;
        out.screen.height = PATTERN_HEIGHT;
        out.screen.refreshHz = PATTERN_FPS;
        return out;
    }

    const DisplayGeometry display = queryMainDisplayGeometry();
    if (!display.found) {
        out.reason = PictureReason::NoDisplay;
        out.detail = "no active display found";
        return out;
    }
    out.screen.width = display.width;
    out.screen.height = display.height;
    out.screen.refreshHz = display.refreshHz;

    if (!preflightMacScreenCaptureAccess()) {
        out.reason = PictureReason::NotPermitted;
        out.detail = "screen recording permission not granted";
        return out;
    }

    out.reason = PictureReason::None;
    return out;
}

PictureStartResult MacPicturePort::start(const PictureStart& what, IPictureSink& sink) {
    stop();
    if (what.video.width < 2U || what.video.height < 2U || what.video.fps == 0U) {
        return {false, PictureStage::Encode, PictureReason::GraphicsFailed,
                "invalid video dimensions or frame rate", 0};
    }

    if (impl_->source == MacPictureSource::Display) {
        const PictureStartResult cap = impl_->startDisplayCapture(what);
        if (!cap.started) return cap;
    } else {
        impl_->patternPool = createPatternPool(what.video.width, what.video.height);
        if (impl_->patternPool == nullptr) {
            return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                    "CVPixelBufferPoolCreate failed", 0};
        }
    }

    impl_->vtCtx = std::make_unique<VtCallbackContext>();
    const VtSessionHandle vt = createVtSession(what, impl_->encoderMode, impl_->vtCtx.get());
    if (vt.session == nullptr) {
        impl_->stopPipeline();
        const PictureReason reason = (vt.lastStatus == kVTCouldNotFindVideoEncoderErr)
                                         ? PictureReason::NoEncoder
                                         : PictureReason::GraphicsFailed;
        return {false, PictureStage::Encode, reason, "VTCompressionSessionCreate failed",
                static_cast<int64_t>(vt.lastStatus)};
    }
    impl_->vtSession = vt.session;
    impl_->vtUsingSoftware = vt.usingSoftware;
    impl_->stopping.store(false, std::memory_order_release);

    impl_->activeStart = what;
    Impl* const rawImpl = impl_.get();
    IPictureSink* const rawSink = &sink;
    impl_->encodeThread =
        std::thread([rawImpl, rawSink] { rawImpl->runEncodeLoop(rawImpl->activeStart, rawSink); });

    return {true, PictureStage::Capture, PictureReason::None, {}, 0};
}

void MacPicturePort::stop() { impl_->stopPipeline(); }

void MacPicturePort::setChangeCallback(std::function<void()> changed) {
    const bool hasCallback = static_cast<bool>(changed);
    {
        const std::lock_guard<std::mutex> lock(impl_->callbackMutex);
        impl_->changed = std::move(changed);
    }
    if (!hasCallback) {
        impl_->unregisterDisplayCallback();
        return;
    }
    if (impl_->source == MacPictureSource::Display && !impl_->displayCallbackRegistered) {
        const CGError reg =
            CGDisplayRegisterReconfigurationCallback(Impl::onDisplayReconfigured, impl_.get());
        impl_->displayCallbackRegistered = (reg == kCGErrorSuccess);
    }
}

void MacPicturePort::orderChanged() noexcept { impl_->wake->notify(); }

void MacPicturePort::setStill(bool still) noexcept {
    impl_->still.store(still, std::memory_order_release);
    impl_->wake->notify();
}

} // namespace satellite::screen
