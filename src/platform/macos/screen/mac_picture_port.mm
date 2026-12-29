// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "core/screen/bitrate_reconfig.h"
#include "core/sys/hot_thread_priority.h"
#include "platform/macos/screen/mac_picture_port.h"

#include "adapters/screen/mac_bitstream.h"
#include "adapters/screen/mac_pattern.h"
#include "core/screen/display_strategy_policy.h"
#include "core/screen/vdisplay_mode_policy.h"
#include "core/screen/win_color_math.h"
#include "core/tracked_mutex.h"
#include "core/sys/timed_wake.h"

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
        screen.encoders[screen.encoderCount++] = {VideoCodec::H264, H264_MAX_SIDE, H264_MAX_SIDE,
                                                  false};
    }
    if (hasHevc && screen.encoderCount < HostScreen::MAX_ENCODERS) {
        const uint32_t maxW = probe.usingSoftware ? HEVC_SW_MAX_WIDTH : HEVC_HW_MAX_SIDE;
        const uint32_t maxH = probe.usingSoftware ? HEVC_SW_MAX_HEIGHT : HEVC_HW_MAX_SIDE;
        const bool hdr10 = !probe.usingSoftware && probe.hasHevcMain10Hardware;
        screen.encoders[screen.encoderCount++] = {VideoCodec::Hevc, maxW, maxH, hdr10};
    }
}

bool wantsHdr10Encode(const PictureStart& what) noexcept {
    return what.video.hdr10 && what.video.codec == VideoCodec::Hevc && what.hdrMode != HdrMode::Sdr;
}

CMVideoCodecType toCmCodec(VideoCodec codec) noexcept {
    switch (codec) {
    case VideoCodec::H264:
        return kCMVideoCodecType_H264;
    case VideoCodec::Hevc:
        return kCMVideoCodecType_HEVC;
    case VideoCodec::Av1:
    case VideoCodec::PyroWave:
        break;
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
    static constexpr uint32_t STATE_IDLE = 0U;
    static constexpr uint32_t STATE_ARMED = 1U;
    static constexpr uint32_t STATE_CALLBACK_WRITING = 2U;
    static constexpr uint32_t STATE_DONE = 3U;

    VideoCodec codec = VideoCodec::H264;
    bool hdr10 = false;
    Hdr10MasteringMetadata hdr10Meta{};
    dispatch_semaphore_t doneSem = nullptr;
    std::atomic<uint64_t> activeGen{0};
    std::atomic<uint32_t> state{STATE_IDLE};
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
bool extractEncodedSample(VideoCodec codec, bool hdr10, const Hdr10MasteringMetadata& hdr10Meta,
                          CMSampleBufferRef sampleBuffer, bool isKeyframe,
                          std::vector<uint8_t>& avccScratch, std::vector<uint8_t>& annexBOut);

void vtOutputCallback(void* outputCallbackRefCon, void* sourceFrameRefCon, OSStatus status,
                      VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    auto* const ctx = static_cast<VtCallbackContext*>(outputCallbackRefCon);
    if (ctx == nullptr) return;
    const auto frameGen = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sourceFrameRefCon));
    if (frameGen == 0U || frameGen != ctx->activeGen.load(std::memory_order_acquire)) return;
    // Atomically transition Armed -> CallbackWriting so runEncodeLoop cannot read
    // or reset any non-atomic fields concurrently on a timeout.
    uint32_t expected = VtCallbackContext::STATE_ARMED;
    if (!ctx->state.compare_exchange_strong(expected, VtCallbackContext::STATE_CALLBACK_WRITING,
                                            std::memory_order_acq_rel, std::memory_order_acquire)) {
        return;
    }
    if (frameGen != ctx->activeGen.load(std::memory_order_acquire)) {
        ctx->state.store(VtCallbackContext::STATE_DONE, std::memory_order_release);
        dispatch_semaphore_signal(ctx->doneSem);
        return;
    }
    ctx->status = status;
    ctx->infoFlags = infoFlags;
    ctx->isKeyframe = false;
    ctx->gotBytes = false;
    if (status == noErr && (infoFlags & kVTEncodeInfo_FrameDropped) == 0U &&
        sampleBuffer != nullptr) {
        ctx->isKeyframe = isSampleKeyframe(sampleBuffer);
        ctx->gotBytes = extractEncodedSample(ctx->codec, ctx->hdr10, ctx->hdr10Meta, sampleBuffer,
                                             ctx->isKeyframe, ctx->avccScratch, ctx->annexB);
    }
    ctx->state.store(VtCallbackContext::STATE_DONE, std::memory_order_release);
    dispatch_semaphore_signal(ctx->doneSem);
}

struct VtSessionHandle {
    VTCompressionSessionRef session = nullptr;
    bool usingSoftware = false;
    bool hdr10Active = false;
    OSStatus lastStatus = noErr;
};

VtSessionHandle createVtSession(const PictureStart& what, MacEncoderMode mode,
                                VtCallbackContext* cbCtx) {
    VtSessionHandle out;
    const bool useHdr10 = wantsHdr10Encode(what);
    if (cbCtx != nullptr) {
        cbCtx->codec = what.video.codec;
        cbCtx->hdr10 = useHdr10;
        cbCtx->hdr10Meta = Hdr10MasteringMetadata{};
    }
    const CMVideoCodecType codec = toCmCodec(what.video.codec);
    const auto width = static_cast<int32_t>(what.video.width);
    const auto height = static_cast<int32_t>(what.video.height);
    const OSType pixelFmt = useHdr10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                     : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    NSDictionary* const srcAttrs = @{
        (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(pixelFmt),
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
    setVtBool(out.session, kVTCompressionPropertyKey_MaximizePowerEfficiency, false);
    setVtBool(out.session, kVTCompressionPropertyKey_AllowFrameReordering, false);
    setVtBool(out.session, kVTCompressionPropertyKey_AllowTemporalCompression, true);
    setVtBool(out.session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, true);
    setVtInt64(out.session, kVTCompressionPropertyKey_MaxKeyFrameInterval, 0);
    setVtInt64(out.session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0);
    setVtInt64(out.session, kVTCompressionPropertyKey_ExpectedFrameRate,
               static_cast<int64_t>(std::max(what.video.fps, 1U)));

    const CFStringRef primaries = useHdr10 ? kCVImageBufferColorPrimaries_ITU_R_2020
                                           : kCVImageBufferColorPrimaries_ITU_R_709_2;
    const CFStringRef transfer = useHdr10 ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
                                          : kCVImageBufferTransferFunction_ITU_R_709_2;
    const CFStringRef matrix =
        useHdr10 ? kCVImageBufferYCbCrMatrix_ITU_R_2020 : kCVImageBufferYCbCrMatrix_ITU_R_709_2;
    const OSStatus p1 =
        VTSessionSetProperty(out.session, kVTCompressionPropertyKey_ColorPrimaries, primaries);
    const OSStatus p2 =
        VTSessionSetProperty(out.session, kVTCompressionPropertyKey_TransferFunction, transfer);
    const OSStatus p3 =
        VTSessionSetProperty(out.session, kVTCompressionPropertyKey_YCbCrMatrix, matrix);
    if (p1 == kVTPropertyNotSupportedErr && p2 == kVTPropertyNotSupportedErr &&
        p3 == kVTPropertyNotSupportedErr) {
        // Software encoders may omit color property overrides; bitstream VUI carries color tags.
    }

    if (what.video.codec == VideoCodec::H264) {
        const OSStatus profSt =
            VTSessionSetProperty(out.session, kVTCompressionPropertyKey_ProfileLevel,
                                 kVTProfileLevel_H264_High_AutoLevel);
        const OSStatus entSt = VTSessionSetProperty(
            out.session, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC);
        if (profSt == kVTPropertyNotSupportedErr && entSt == kVTPropertyNotSupportedErr) {}
    } else if (useHdr10) {
        const OSStatus profSt =
            VTSessionSetProperty(out.session, kVTCompressionPropertyKey_ProfileLevel,
                                 kVTProfileLevel_HEVC_Main10_AutoLevel);
        out.hdr10Active = (profSt == noErr);
        if (cbCtx != nullptr) cbCtx->hdr10 = out.hdr10Active;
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

CVPixelBufferPoolRef createPatternPool(uint32_t width, uint32_t height, bool hdr10) {
    const OSType pixelFmt = hdr10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                  : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary* const poolAttrs = @{
        (__bridge NSString*)kCVPixelBufferPoolMinimumBufferCountKey : @4,
    };
    NSDictionary* const pbAttrs = @{
        (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(pixelFmt),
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
                                          const PatternRenderParams& params, bool hdr10) {
    if (pool == nullptr) return nullptr;
    CVPixelBufferRef pb = nullptr;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess ||
        pb == nullptr) {
        return nullptr;
    }
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                          hdr10 ? kCVImageBufferColorPrimaries_ITU_R_2020
                                : kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                          hdr10 ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
                                : kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                          hdr10 ? kCVImageBufferYCbCrMatrix_ITU_R_2020
                                : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);

    if (CVPixelBufferLockBaseAddress(pb, 0U) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return nullptr;
    }
    bool rendered = false;
    if (!hdr10) {
        Nv12Surface surface;
        surface.yPlane = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0U));
        surface.yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0U);
        surface.uvPlane = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1U));
        surface.uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1U);
        rendered = renderPatternNv12(params, surface);
    } else {
        auto* const yBytes = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0U));
        const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0U);
        auto* const uvBytes = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1U));
        const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1U);
        if (yBytes != nullptr && uvBytes != nullptr && params.width >= 2U && params.height >= 2U) {
            const uint32_t barShift =
                static_cast<uint32_t>((params.frameIndex * 16U) % std::max(params.width, 1U));
            for (uint32_t y = 0U; y < params.height; ++y) {
                auto* const yRow = reinterpret_cast<uint16_t*>(yBytes + size_t{y} * yStride);
                for (uint32_t x = 0U; x < params.width; ++x) {
                    const uint32_t band = (((x + barShift) * 8U) / params.width) & 7U;
                    // 10-bit PQ BT.2020 limited luma steps (64..940) shifted into P010 MSBs.
                    const auto y10 = static_cast<uint16_t>(64U + band * 120U);
                    yRow[x] = static_cast<uint16_t>(y10 << 6U);
                }
            }
            const uint32_t uvH = params.height / 2U;
            const uint32_t uvW = params.width / 2U;
            for (uint32_t cy = 0U; cy < uvH; ++cy) {
                auto* const uvRow = reinterpret_cast<uint16_t*>(uvBytes + size_t{cy} * uvStride);
                for (uint32_t cx = 0U; cx < uvW; ++cx) {
                    const uint32_t band = (((cx * 2U + barShift) * 8U) / params.width) & 7U;
                    const auto u10 = static_cast<uint16_t>(band % 2U == 0U ? 512U : 448U);
                    const auto v10 = static_cast<uint16_t>(band % 3U == 0U ? 576U : 512U);
                    uvRow[size_t{cx} * 2U] = static_cast<uint16_t>(u10 << 6U);
                    uvRow[size_t{cx} * 2U + 1U] = static_cast<uint16_t>(v10 << 6U);
                }
            }
            rendered = true;
        }
    }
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
    std::atomic<uint32_t> expectedPixelFormat{0U};
    std::atomic<uint32_t> expectedWidth{0U};
    std::atomic<uint32_t> expectedHeight{0U};
    std::atomic<bool> blocked{false};
    std::atomic<bool> captureFailed{false};
    std::atomic<int64_t> captureErrorCode{0};
    std::shared_ptr<satellite::TimedWake> wake;

    void setExpectedFormat(OSType pixelFmt, uint32_t width, uint32_t height) noexcept {
        expectedPixelFormat.store(static_cast<uint32_t>(pixelFmt), std::memory_order_release);
        expectedWidth.store(width, std::memory_order_release);
        expectedHeight.store(height, std::memory_order_release);
    }

    bool matchesExpectedFormat(CVPixelBufferRef image) const noexcept {
        if (image == nullptr) return false;
        const uint32_t wantFmt = expectedPixelFormat.load(std::memory_order_acquire);
        const uint32_t wantW = expectedWidth.load(std::memory_order_acquire);
        const uint32_t wantH = expectedHeight.load(std::memory_order_acquire);
        if (wantFmt != 0U &&
            static_cast<uint32_t>(CVPixelBufferGetPixelFormatType(image)) != wantFmt) {
            return false;
        }
        if (wantW != 0U && static_cast<uint32_t>(CVPixelBufferGetWidth(image)) != wantW) {
            return false;
        }
        if (wantH != 0U && static_cast<uint32_t>(CVPixelBufferGetHeight(image)) != wantH) {
            return false;
        }
        return true;
    }

    // Must only be called when both captureQueue (via dispatch_sync) and encodeThread (joined)
    // are quiescent, so no producer or consumer is accessing slots.
    void flush() noexcept {
        for (Slot& slot : slots) {
            if (slot.buffer != nullptr) {
                CVPixelBufferRelease(slot.buffer);
                slot.buffer = nullptr;
            }
            slot.capturedAt = {};
        }
        writeIdx = 0U;
        readIdx = 2U;
        readyIdx.store(1U, std::memory_order_release);
    }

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
        // Release the previously consumed readIdx IOSurface BEFORE swapping it
        // back into readyIdx so SCStream's IOSurface pool never starves.
        if (slots[readIdx].buffer != nullptr) {
            CVPixelBufferRelease(slots[readIdx].buffer);
            slots[readIdx].buffer = nullptr;
        }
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

bool extractEncodedSample(VideoCodec codec, bool hdr10, const Hdr10MasteringMetadata& hdr10Meta,
                          CMSampleBufferRef sampleBuffer, bool isKeyframe,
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
    std::span<const uint8_t> avccSpan;
    char* directPtr = nullptr;
    size_t lengthAtOffset = 0U;
    size_t totalLength = 0U;
    if (CMBlockBufferIsRangeContiguous(block, 0U, dataLen) != 0 &&
        CMBlockBufferGetDataPointer(block, 0U, &lengthAtOffset, &totalLength, &directPtr) ==
            kCMBlockBufferNoErr &&
        directPtr != nullptr && lengthAtOffset >= dataLen) {
        avccSpan = {reinterpret_cast<const uint8_t*>(directPtr), dataLen};
    } else {
        avccScratch.resize(dataLen);
        if (CMBlockBufferCopyDataBytes(block, 0U, dataLen, avccScratch.data()) !=
            kCMBlockBufferNoErr) {
            return false;
        }
        avccSpan = avccScratch;
    }

    const ColorProfile profile = (codec == VideoCodec::Hevc && hdr10)
                                     ? ColorProfile::Hdr10PqBt2020Limited
                                     : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> seiMeta =
        (profile == ColorProfile::Hdr10PqBt2020Limited)
            ? std::optional<Hdr10MasteringMetadata>{hdr10Meta}
            : std::nullopt;
    return convertLengthPrefixedToAnnexB(
        codec, avccSpan, static_cast<uint32_t>(nalLenSize),
        std::span<const std::span<const uint8_t>>(params.data(), paramCount), isKeyframe, annexBOut,
        profile, seiMeta);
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
        // Drop stale pre-reconfigure buffers whose pixel format or dimensions no longer match
        // the newly configured SCStream / VTCompressionSession.
        if (!box->matchesExpectedFormat(image)) return;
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
    probe.hasHevcMain10Hardware = probe.hasHevcHardware && isAppleSiliconMac();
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
    std::shared_ptr<MacVirtualDisplayPort> vdisplay;
    std::shared_ptr<MacDisplayTopologyPort> topology;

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
    bool activeHdr10 = false;
    bool ownsVirtualDisplay = false;
    CVPixelBufferPoolRef patternPool = nullptr;
    std::thread encodeThread;
    PictureStart activeStart;

    Impl(MacPictureSource src, MacEncoderMode mode, std::shared_ptr<MacVirtualDisplayPort> vd,
         std::shared_ptr<MacDisplayTopologyPort> topo)
        : source(src), encoderMode(mode),
          vdisplay(vd ? std::move(vd) : std::make_shared<MacVirtualDisplayPort>()),
          topology(topo ? std::move(topo) : std::make_shared<MacDisplayTopologyPort>(vdisplay)) {}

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
        if (ownsVirtualDisplay && vdisplay) {
            vdisplay->stopVirtualDisplay();
            ownsVirtualDisplay = false;
        }
        activeHdr10 = false;
        mailbox.reset();
    }

    static SCStreamConfiguration* buildStreamConfiguration(const PictureStart& what,
                                                           bool useHdr10) {
        SCStreamConfiguration* const cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = what.video.width;
        cfg.height = what.video.height;
        if (useHdr10) {
            cfg.pixelFormat = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            cfg.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_2020;
            cfg.colorSpaceName = kCGColorSpaceITUR_2100_PQ;
            if (@available(macOS 15.0, *)) {
                cfg.captureDynamicRange = SCCaptureDynamicRangeHDRCanonicalDisplay;
            }
        } else {
            cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            cfg.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2;
            cfg.colorSpaceName = kCGColorSpaceITUR_709;
            if (@available(macOS 15.0, *)) { cfg.captureDynamicRange = SCCaptureDynamicRangeSDR; }
        }
        cfg.showsCursor = what.cursorChannel ? NO : YES;
        cfg.scalesToFit = YES;
        cfg.queueDepth = 4;
        cfg.minimumFrameInterval =
            CMTimeMake(1, static_cast<int32_t>(std::max(what.video.fps, 1U)));
        cfg.capturesAudio = NO;
        return cfg;
    }

    VirtualDisplayStartSpec buildVirtualSpec(const PictureStart& what, bool useHdr10,
                                             const VirtualDisplayDriverInfo& vdInfo) const {
        VirtualDisplayStartSpec vspec;
        vspec.strategy = what.displayStrategy;
        vspec.clientIdentitySlot = what.clientIdentitySlot;
        vspec.clientSerial = vdisplayEdidSerial(what.clientIdentitySlot);
        vspec.cursorSeparate = what.cursorChannel;

        VirtualDisplayModeRequest mreq;
        mreq.platform = HostPlatform::MacOS;
        mreq.driverId = VirtualDisplayDriverId::CgVirtualDisplay;
        mreq.macMaxRefreshHz =
            vdInfo.maxRefreshHz > 0U ? vdInfo.maxRefreshHz : VDISPLAY_MAC_DEFAULT_MAX_HZ;
        mreq.viewerDisplayWidth = what.video.width;
        mreq.viewerDisplayHeight = what.video.height;
        mreq.viewerDisplayRefreshHz = what.video.fps;
        mreq.viewerCodecMaxWidth = std::max(what.video.width, 3840U);
        mreq.viewerCodecMaxHeight = std::max(what.video.height, 2160U);
        mreq.viewerCodecMaxFps = std::max(what.video.fps, mreq.macMaxRefreshHz);
        mreq.hostEncoderMaxWidth = HEVC_HW_MAX_SIDE;
        mreq.hostEncoderMaxHeight = HEVC_HW_MAX_SIDE;
        mreq.hostEncoderMaxFps = mreq.macMaxRefreshHz;
        mreq.refreshMultiplier = what.refreshMultiplier;
        mreq.hdr10Requested = useHdr10;
        mreq.hdr10Supported = isAppleSiliconMac();
        vspec.mode = computeVirtualDisplayMode(mreq);
        return vspec;
    }

    bool updateDisplayCaptureInPlace(const PictureStart& next, bool useHdr10) {
        @autoreleasepool {
            if (stream == nil) return false;
            if (ownsVirtualDisplay && vdisplay) {
                const VirtualDisplayDriverInfo vdInfo = vdisplay->probeDriver();
                const VirtualDisplayStartSpec vspec = buildVirtualSpec(next, useHdr10, vdInfo);
                std::string vdErr;
                if (!vdisplay->updateVirtualDisplayMode(vspec, vdErr)) return false;
            }
            SCStreamConfiguration* const cfg = buildStreamConfiguration(next, useHdr10);
            __block NSError* updateError = nil;
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            [stream updateConfiguration:cfg
                      completionHandler:^(NSError* err) {
                        updateError = err;
                        dispatch_semaphore_signal(sem);
                      }];
            const dispatch_time_t limit =
                dispatch_time(DISPATCH_TIME_NOW, CAPTURE_SETUP_WAIT_SEC * NSEC_PER_SEC);
            if (dispatch_semaphore_wait(sem, limit) != 0) return false;
            return updateError == nil;
        }
    }

    PictureStartResult startDisplayCapture(const PictureStart& what, bool useHdr10) {
        @autoreleasepool {
            if (!preflightMacScreenCaptureAccess()) {
                return {false, PictureStage::Capture, PictureReason::NotPermitted,
                        "screen recording permission not granted", 0};
            }

            CGDirectDisplayID desiredDisplayId = kCGNullDirectDisplay;
            const VirtualDisplayDriverInfo vdInfo =
                vdisplay ? vdisplay->probeDriver() : VirtualDisplayDriverInfo{};
            const bool wantVirtual =
                what.displayStrategy == DisplayStrategy::VirtualCapture ||
                (what.displayStrategy == DisplayStrategy::Auto && vdInfo.installed);

            if (wantVirtual && vdisplay) {
                const VirtualDisplayStartSpec vspec = buildVirtualSpec(what, useHdr10, vdInfo);

                std::string vdErr;
                const VirtualDisplayState vdState = vdisplay->startVirtualDisplay(vspec, vdErr);
                if (vdState.active && vdisplay->activeDisplayId() != kCGNullDirectDisplay) {
                    desiredDisplayId = vdisplay->activeDisplayId();
                    ownsVirtualDisplay = true;
                } else if (what.displayStrategy == DisplayStrategy::VirtualCapture) {
                    return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                            vdErr.empty() ? "CGVirtualDisplay failed to start" : vdErr, 0};
                }
            }

            if (desiredDisplayId == kCGNullDirectDisplay && !what.physicalDisplayId.empty()) {
                if (const std::optional<uint32_t> resolved =
                        findMacDisplayByOpaqueId(what.physicalDisplayId)) {
                    desiredDisplayId = static_cast<CGDirectDisplayID>(*resolved);
                }
            }
            if (desiredDisplayId == kCGNullDirectDisplay) { desiredDisplayId = CGMainDisplayID(); }
            if (desiredDisplayId == kCGNullDirectDisplay) {
                if (ownsVirtualDisplay && vdisplay) {
                    vdisplay->stopVirtualDisplay();
                    ownsVirtualDisplay = false;
                }
                return {false, PictureStage::Capture, PictureReason::NoDisplay,
                        "no active display found", 0};
            }

            SCDisplay* targetDisplay = nil;
            const int maxAttempts = ownsVirtualDisplay ? 10 : 1;
            int64_t lastContentErr = 0;
            bool contentFailed = false;
            for (int attempt = 0; attempt < maxAttempts && targetDisplay == nil; ++attempt) {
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
                    if (ownsVirtualDisplay && vdisplay) {
                        vdisplay->stopVirtualDisplay();
                        ownsVirtualDisplay = false;
                    }
                    return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                            "ScreenCaptureKit shareable content timed out", 0};
                }
                if (contentError != nil || content == nil) {
                    lastContentErr =
                        contentError != nil ? static_cast<int64_t>(contentError.code) : 0;
                    contentFailed = true;
                    break;
                }
                for (SCDisplay* disp in content.displays) {
                    if (disp.displayID == desiredDisplayId) {
                        targetDisplay = disp;
                        break;
                    }
                }
                if (targetDisplay == nil && !ownsVirtualDisplay && content.displays.count > 0U) {
                    targetDisplay = content.displays.firstObject;
                }
                if (targetDisplay == nil && attempt + 1 < maxAttempts) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }

            if (contentFailed) {
                if (ownsVirtualDisplay && vdisplay) {
                    vdisplay->stopVirtualDisplay();
                    ownsVirtualDisplay = false;
                }
                const PictureReason reason = preflightMacScreenCaptureAccess()
                                                 ? PictureReason::GraphicsFailed
                                                 : PictureReason::NotPermitted;
                return {false, PictureStage::Capture, reason,
                        "ScreenCaptureKit shareable content failed", lastContentErr};
            }
            if (targetDisplay == nil) {
                if (ownsVirtualDisplay && vdisplay) {
                    vdisplay->stopVirtualDisplay();
                    ownsVirtualDisplay = false;
                }
                return {false, PictureStage::Capture, PictureReason::NoDisplay,
                        "no shareable display found", 0};
            }

            SCContentFilter* const filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay
                                                                    excludingWindows:@[]];
            SCStreamConfiguration* const cfg = buildStreamConfiguration(what, useHdr10);

            auto box = std::make_shared<FrameMailbox>();
            box->wake = wake;
            box->setExpectedFormat(useHdr10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                   what.video.width, what.video.height);
            SatelliteMacStreamDelegate* const delegate =
                [[SatelliteMacStreamDelegate alloc] initWithMailbox:box];
            SCStream* const scStream = [[SCStream alloc] initWithFilter:filter
                                                          configuration:cfg
                                                               delegate:delegate];
            if (captureQueue == nullptr) {
                dispatch_queue_attr_t const attr = dispatch_queue_attr_make_with_qos_class(
                    DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
                captureQueue =
                    dispatch_queue_create("com.tinkernorth.satellite.screen.capture", attr);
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
        const HotThreadPriority hotPriority;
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
        BitrateReconfigGate bitrateGate;
        int64_t encodedSeq = 0;
        uint64_t frameGen = 0U;

        // Pattern mode state: render frame 1 immediately so the opening keyframe answers fast.
        const Clock::time_point patternStart = Clock::now();
        Clock::time_point nextPatternAt = patternStart + interval;
        uint64_t patternIndex = 0ULL;
        if (source == MacPictureSource::Pattern) {
            ++patternIndex;
            lastBuffer = renderPooledPatternFrame(
                patternPool, {what.video.width, what.video.height, patternIndex, 0ULL, fps},
                activeHdr10);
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
                                patternPool,
                                {what.video.width, what.video.height, patternIndex, elapsedMs, fps},
                                activeHdr10);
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
                        const OSType wantFmt =
                            wantsHdr10Encode(what)
                                ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
                        const bool formatOk =
                            incoming != nullptr &&
                            CVPixelBufferGetPixelFormatType(incoming) == wantFmt &&
                            static_cast<uint32_t>(CVPixelBufferGetWidth(incoming)) ==
                                what.video.width &&
                            static_cast<uint32_t>(CVPixelBufferGetHeight(incoming)) ==
                                what.video.height;
                        if (formatOk) {
                            lastBuffer = incoming;
                            lastBufferOwned = false;
                            lastCapturedAt = incomingAt;
                            fresh = true;
                        }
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
                    if (order->kind != PictureOrderKind::Again) {
                        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
                        if (bitrateGate.shouldReconfigure(currentBps, desiredBps, nowUs)) {
                            applyBitrate(vtSession, desiredBps, fps);
                            currentBps = desiredBps;
                            bitrateGate.record(nowUs);
                        }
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
                        vtCtx->status = noErr;
                        vtCtx->infoFlags = 0U;
                        vtCtx->isKeyframe = false;
                        vtCtx->gotBytes = false;
                        vtCtx->activeGen.store(gen, std::memory_order_release);
                        vtCtx->state.store(VtCallbackContext::STATE_ARMED,
                                           std::memory_order_release);

                        VTEncodeInfoFlags submitFlags = 0U;
                        const OSStatus submitStatus = VTCompressionSessionEncodeFrame(
                            vtSession, lastBuffer, pts, dur,
                            forceKeyframe ? forceKeyFrameDict : nullptr,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(gen)), &submitFlags);

                        OSStatus completeStatus = noErr;
                        OSStatus cbStatus = noErr;
                        VTEncodeInfoFlags cbInfo = 0U;
                        bool cbCompleted = false;

                        const auto isDone = [&]() noexcept {
                            return vtCtx->state.load(std::memory_order_acquire) ==
                                   VtCallbackContext::STATE_DONE;
                        };

                        if (submitStatus == noErr) {
                            const auto wait500ms = []() {
                                return dispatch_time(DISPATCH_TIME_NOW, 500LL * NSEC_PER_MSEC);
                            };
                            if (vtUsingSoftware) {
                                completeStatus = VTCompressionSessionCompleteFrames(vtSession, pts);
                                if (!isDone()) {
                                    static_cast<void>(
                                        dispatch_semaphore_wait(vtCtx->doneSem, wait500ms()));
                                }
                            } else {
                                if (!isDone() &&
                                    dispatch_semaphore_wait(vtCtx->doneSem, wait500ms()) != 0) {
                                    completeStatus =
                                        VTCompressionSessionCompleteFrames(vtSession, pts);
                                    if (!isDone()) {
                                        static_cast<void>(
                                            dispatch_semaphore_wait(vtCtx->doneSem, wait500ms()));
                                    }
                                }
                            }
                        }

                        // Atomically disarm: if callback hasn't claimed ownership yet, move
                        // Armed -> Idle cleanly without reading callback-owned fields. If callback
                        // is already in CallbackWriting, wait for doneSem so we never race it.
                        uint32_t expected = VtCallbackContext::STATE_ARMED;
                        if (vtCtx->state.compare_exchange_strong(
                                expected, VtCallbackContext::STATE_IDLE, std::memory_order_acq_rel,
                                std::memory_order_acquire)) {
                            vtCtx->activeGen.store(0U, std::memory_order_release);
                            cbCompleted = false;
                        } else {
                            while (vtCtx->state.load(std::memory_order_acquire) !=
                                   VtCallbackContext::STATE_DONE) {
                                static_cast<void>(
                                    dispatch_semaphore_wait(vtCtx->doneSem, DISPATCH_TIME_FOREVER));
                            }
                            cbCompleted = (submitStatus == noErr);
                            cbStatus = vtCtx->status;
                            cbInfo = vtCtx->infoFlags;
                            frameKeyframe = vtCtx->isKeyframe;
                            frameGotBytes = vtCtx->gotBytes;
                            vtCtx->activeGen.store(0U, std::memory_order_release);
                            vtCtx->state.store(VtCallbackContext::STATE_IDLE,
                                               std::memory_order_release);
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
                                activeHdr10 = rebuilt.hdr10Active;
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
                    pic.hdr10 = activeHdr10;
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

MacPicturePort::MacPicturePort(MacPictureSource source, MacEncoderMode encoderMode,
                               std::shared_ptr<MacVirtualDisplayPort> vdisplay,
                               std::shared_ptr<MacDisplayTopologyPort> topology)
    : impl_(std::make_shared<Impl>(source, encoderMode, std::move(vdisplay), std::move(topology))) {
}

MacPicturePort::~MacPicturePort() {
    impl_->unregisterDisplayCallback();
    impl_->stopPipeline();
}

PictureSupport MacPicturePort::support() {
    PictureSupport out;
    out.maxReferenceDistance = 1U;
    out.blankPhysicalSupported = false;
    out.physicalMonitorsBlanked = false;

    const MacEncoderProbe probe = probeMacVideoEncoders(impl_->encoderMode);
    fillEncoders(probe, out.screen);
    out.encoderName = probe.encoderName;
    out.softwareEncoder = probe.usingSoftware;
    out.hdr10Supported = !probe.usingSoftware && probe.hasHevcMain10Hardware;
    out.screen.hdr10 = out.hdr10Supported;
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

    if (impl_->vdisplay) out.virtualDisplayDriver = impl_->vdisplay->probeDriver();
    if (impl_->topology) out.displays = impl_->topology->listDisplays();

    const DisplayGeometry display = queryMainDisplayGeometry();
    if (!display.found) {
        if (!out.virtualDisplayDriver.installed) {
            out.reason = PictureReason::NoDisplay;
            out.detail = "no active display found";
            return out;
        }
        out.screen.width = VDISPLAY_FALLBACK_WIDTH;
        out.screen.height = VDISPLAY_FALLBACK_HEIGHT;
        out.screen.refreshHz = out.virtualDisplayDriver.maxRefreshHz > 0U
                                   ? out.virtualDisplayDriver.maxRefreshHz
                                   : 60U;
    } else {
        out.screen.width = display.width;
        out.screen.height = display.height;
        out.screen.refreshHz = display.refreshHz;
    }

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

    const bool useHdr10 = wantsHdr10Encode(what);
    if (impl_->source == MacPictureSource::Display) {
        const PictureStartResult cap = impl_->startDisplayCapture(what, useHdr10);
        if (!cap.started) return cap;
    } else {
        impl_->patternPool = createPatternPool(what.video.width, what.video.height, useHdr10);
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
    impl_->activeHdr10 = vt.hdr10Active;
    impl_->stopping.store(false, std::memory_order_release);

    impl_->activeStart = what;
    Impl* const rawImpl = impl_.get();
    IPictureSink* const rawSink = &sink;
    impl_->encodeThread =
        std::thread([rawImpl, rawSink] { rawImpl->runEncodeLoop(rawImpl->activeStart, rawSink); });

    return {true, PictureStage::Capture, PictureReason::None, {}, 0};
}

PictureStartResult MacPicturePort::reconfigure(const PictureStart& next, IPictureSink& sink) {
    if (next.video.width < 2U || next.video.height < 2U || next.video.fps == 0U) {
        stop();
        return {false, PictureStage::Encode, PictureReason::GraphicsFailed,
                "invalid video dimensions or frame rate", 0};
    }

    const bool running = impl_->encodeThread.joinable() && impl_->vtSession != nullptr;
    if (!running) {
        stop();
        return start(next, sink);
    }

    const bool useHdr10 = wantsHdr10Encode(next);
    if (impl_->source == MacPictureSource::Display) {
        const VirtualDisplayDriverInfo vdInfo =
            impl_->vdisplay ? impl_->vdisplay->probeDriver() : VirtualDisplayDriverInfo{};
        const bool nextWantsVirtual =
            next.displayStrategy == DisplayStrategy::VirtualCapture ||
            (next.displayStrategy == DisplayStrategy::Auto && vdInfo.installed);
        const bool hdrChangedOnVirtual =
            impl_->ownsVirtualDisplay && (useHdr10 != impl_->activeHdr10);
        const bool physicalTargetChanged =
            !impl_->ownsVirtualDisplay &&
            (next.physicalDisplayId != impl_->activeStart.physicalDisplayId);
        if (nextWantsVirtual != impl_->ownsVirtualDisplay || hdrChangedOnVirtual ||
            physicalTargetChanged) {
            stop();
            return start(next, sink);
        }
    }

    // Pause only the encode loop so SCStream and CGVirtualDisplay stay mounted.
    impl_->stopping.store(true, std::memory_order_release);
    impl_->wake->notify();
    if (impl_->encodeThread.joinable()) impl_->encodeThread.join();

    if (impl_->source == MacPictureSource::Display) {
        if (!impl_->updateDisplayCaptureInPlace(next, useHdr10)) {
            stop();
            return start(next, sink);
        }
        // Drain captureQueue, flush any pre-switch CVPixelBuffers in the mailbox, and update
        // expected pixel format/dimensions so a stale 10-bit PQ or old-resolution buffer can
        // never enter the newly created VTCompressionSession.
        const OSType nextPixelFmt = useHdr10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        if (impl_->captureQueue != nullptr) {
            auto box = impl_->mailbox;
            const uint32_t nextW = next.video.width;
            const uint32_t nextH = next.video.height;
            dispatch_sync(impl_->captureQueue, ^{
              if (box) {
                  box->setExpectedFormat(nextPixelFmt, nextW, nextH);
                  box->flush();
              }
            });
        } else if (impl_->mailbox) {
            impl_->mailbox->setExpectedFormat(nextPixelFmt, next.video.width, next.video.height);
            impl_->mailbox->flush();
        }
    } else {
        CVPixelBufferPoolRef const nextPool =
            createPatternPool(next.video.width, next.video.height, useHdr10);
        if (nextPool == nullptr) {
            stop();
            return {false, PictureStage::Capture, PictureReason::GraphicsFailed,
                    "CVPixelBufferPoolCreate failed", 0};
        }
        if (impl_->patternPool != nullptr) CVPixelBufferPoolRelease(impl_->patternPool);
        impl_->patternPool = nextPool;
    }

    if (impl_->vtSession != nullptr) {
        if (impl_->vtCtx) impl_->vtCtx->activeGen.store(0U, std::memory_order_release);
        VTCompressionSessionInvalidate(impl_->vtSession);
        CFRelease(impl_->vtSession);
        impl_->vtSession = nullptr;
    }
    impl_->vtCtx = std::make_unique<VtCallbackContext>();
    const VtSessionHandle vt = createVtSession(next, impl_->encoderMode, impl_->vtCtx.get());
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
    impl_->activeHdr10 = vt.hdr10Active;
    impl_->stopping.store(false, std::memory_order_release);
    impl_->activeStart = next;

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
