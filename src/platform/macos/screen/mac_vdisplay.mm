// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_vdisplay.h"

#include "core/hex.h"
#include "core/tracked_mutex.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

// ARC-safe runtime protocols matching CoreGraphics' CGVirtualDisplay classes.
// Zero private framework linkage: every class is resolved via NSClassFromString
// and every selector is verified via instancesRespondToSelector: before use.
@protocol SatelliteCGVirtualDisplayModeProto <NSObject>
- (nullable instancetype)initWithWidth:(uint32_t)width
                                height:(uint32_t)height
                           refreshRate:(double)refreshRate;
@end

@protocol SatelliteCGVirtualDisplaySettingsProto <NSObject>
- (void)setHiDPI:(uint32_t)hiDPI;
- (void)setModes:(NSArray*)modes;
@end

@protocol SatelliteCGVirtualDisplayDescriptorProto <NSObject>
- (void)setName:(NSString*)name;
- (void)setMaxPixelsWide:(uint32_t)maxPixelsWide;
- (void)setMaxPixelsHigh:(uint32_t)maxPixelsHigh;
- (void)setSizeInMillimeters:(CGSize)sizeInMillimeters;
- (void)setVendorID:(uint32_t)vendorID;
- (void)setProductID:(uint32_t)productID;
- (void)setSerialNum:(uint32_t)serialNum;
- (void)setDispatchQueue:(dispatch_queue_t)queue;
- (void)setTerminationHandler:(void (^)(id display, id error))handler;
@optional
- (void)setRedPrimary:(CGPoint)redPrimary;
- (void)setGreenPrimary:(CGPoint)greenPrimary;
- (void)setBluePrimary:(CGPoint)bluePrimary;
- (void)setWhitePoint:(CGPoint)whitePoint;
@end

@protocol SatelliteCGVirtualDisplayProto <NSObject>
- (nullable instancetype)initWithDescriptor:(id)descriptor;
- (BOOL)applySettings:(id)settings;
- (uint32_t)displayID;
@end

namespace satellite::screen {

namespace {

constexpr uint32_t SATELLITE_MAC_VENDOR_ID = 0x5341U;
constexpr double REFERENCE_WIDTH_MM = 527.0;

struct RuntimeClasses {
    Class displayClass = Nil;
    Class descriptorClass = Nil;
    Class settingsClass = Nil;
    Class modeClass = Nil;
    bool allRequiredSelectors = false;
    bool hasColorPrimaries = false;
};

RuntimeClasses resolveRuntimeClasses() noexcept {
    RuntimeClasses out;
    @autoreleasepool {
        out.displayClass = NSClassFromString(@"CGVirtualDisplay");
        out.descriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor");
        out.settingsClass = NSClassFromString(@"CGVirtualDisplaySettings");
        out.modeClass = NSClassFromString(@"CGVirtualDisplayMode");
        if (out.displayClass == Nil || out.descriptorClass == Nil || out.settingsClass == Nil ||
            out.modeClass == Nil) {
            return out;
        }

        const bool displayOk =
            [out.displayClass instancesRespondToSelector:@selector(initWithDescriptor:)] &&
            [out.displayClass instancesRespondToSelector:@selector(applySettings:)] &&
            [out.displayClass instancesRespondToSelector:@selector(displayID)];

        const bool descriptorOk =
            [out.descriptorClass instancesRespondToSelector:@selector(setName:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setMaxPixelsWide:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setMaxPixelsHigh:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setSizeInMillimeters:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setVendorID:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setProductID:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setSerialNum:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setDispatchQueue:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setTerminationHandler:)];

        const bool settingsOk =
            [out.settingsClass instancesRespondToSelector:@selector(setHiDPI:)] &&
            [out.settingsClass instancesRespondToSelector:@selector(setModes:)];

        const bool modeOk =
            [out.modeClass instancesRespondToSelector:@selector(initWithWidth:height:refreshRate:)];

        out.allRequiredSelectors = displayOk && descriptorOk && settingsOk && modeOk;
        out.hasColorPrimaries =
            [out.descriptorClass instancesRespondToSelector:@selector(setRedPrimary:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setGreenPrimary:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setBluePrimary:)] &&
            [out.descriptorClass instancesRespondToSelector:@selector(setWhitePoint:)];
    }
    return out;
}

uint32_t queryMaxWindowServerRefreshHz() noexcept {
    uint32_t maxHz = VDISPLAY_MAC_DEFAULT_MAX_HZ;
    std::array<CGDirectDisplayID, 16> active{};
    uint32_t count = 0U;
    if (CGGetActiveDisplayList(static_cast<uint32_t>(active.size()), active.data(), &count) ==
        kCGErrorSuccess) {
        for (uint32_t i = 0U; i < count; ++i) {
            CGDisplayModeRef const mode = CGDisplayCopyDisplayMode(active[i]);
            if (mode == nullptr) continue;
            const double rate = CGDisplayModeGetRefreshRate(mode);
            CGDisplayModeRelease(mode);
            if (rate > static_cast<double>(maxHz) && rate <= 240.0) {
                maxHz = static_cast<uint32_t>(std::lround(rate));
            }
        }
    }
    return snapMacRefreshHz(maxHz, 240U);
}

uint32_t fnv1a32DisplayId(uint32_t displayId) noexcept {
    uint32_t hash = 2166136261U;
    constexpr std::array<uint8_t, 4> TAG = {'m', 'a', 'c', ':'};
    for (const uint8_t b : TAG) {
        hash ^= b;
        hash *= 16777619U;
    }
    for (uint32_t i = 0U; i < 4U; ++i) {
        hash ^= (displayId >> (i * 8U)) & 0xFFU;
        hash *= 16777619U;
    }
    return hash;
}

} // namespace

MacOsVersion currentMacOsVersion() noexcept {
    MacOsVersion out;
    @autoreleasepool {
        const NSOperatingSystemVersion ver = NSProcessInfo.processInfo.operatingSystemVersion;
        out.major = ver.majorVersion > 0 ? static_cast<uint32_t>(ver.majorVersion) : 0U;
        out.minor = ver.minorVersion > 0 ? static_cast<uint32_t>(ver.minorVersion) : 0U;
        out.patch = ver.patchVersion > 0 ? static_cast<uint32_t>(ver.patchVersion) : 0U;
    }
    return out;
}

bool isAppleSiliconMac() noexcept {
#if defined(__arm64__) || defined(__aarch64__)
    return true;
#else
    int arm64 = 0;
    size_t len = sizeof(arm64);
    if (sysctlbyname("hw.optional.arm64", &arm64, &len, nullptr, 0U) == 0) return arm64 != 0;
    return false;
#endif
}

MacVirtualDisplayProbe probeMacVirtualDisplayRuntime(bool hevcMain10HardwareAvailable) {
    MacVirtualDisplayProbe out;
    out.osVersion = currentMacOsVersion();
    const RuntimeClasses classes = resolveRuntimeClasses();
    out.hasCgVirtualDisplayClass = (classes.displayClass != Nil);
    out.hasDescriptorClass = (classes.descriptorClass != Nil);
    out.hasSettingsClass = (classes.settingsClass != Nil);
    out.hasModeClass = (classes.modeClass != Nil);
    out.allRequiredSelectorsPresent = classes.allRequiredSelectors;
    out.screenCapturePermitted = CGPreflightScreenCaptureAccess();
    out.appleSilicon = isAppleSiliconMac();
    out.hevcMain10HardwareAvailable = hevcMain10HardwareAvailable;
    out.maxWindowServerRefreshHz = queryMaxWindowServerRefreshHz();
    return out;
}

std::string formatMacDisplayId(uint32_t displayId) {
    return "disp:" + hexEncodeBE32(fnv1a32DisplayId(displayId));
}

struct MacVirtualDisplayPort::Impl {
    mutable TrackedMutex mtx{"mac.vdisplay"};
    id<SatelliteCGVirtualDisplayProto> display = nil;
    dispatch_queue_t queue = nullptr;
    VirtualDisplayState state{};
    uint32_t maxPixelsWide = 0U;
    uint32_t maxPixelsHigh = 0U;
    std::atomic<uint32_t> activeDisplayId{0U};

    void releaseLocked() noexcept {
        @autoreleasepool {
            display = nil;
        }
        state = {};
        maxPixelsWide = 0U;
        maxPixelsHigh = 0U;
        activeDisplayId.store(0U, std::memory_order_release);
    }
};

MacVirtualDisplayPort::MacVirtualDisplayPort() : impl_(std::make_shared<Impl>()) {}

MacVirtualDisplayPort::~MacVirtualDisplayPort() { MacVirtualDisplayPort::stopVirtualDisplay(); }

VirtualDisplayDriverInfo MacVirtualDisplayPort::probeDriver() {
    VirtualDisplayDriverInfo info;
    const MacVirtualDisplayProbe probe =
        probeMacVirtualDisplayRuntime(/*hevcMain10HardwareAvailable=*/false);
    const MacVirtualDisplayDecision decision = evaluateMacVirtualDisplay(
        probe, VDISPLAY_FALLBACK_WIDTH, VDISPLAY_FALLBACK_HEIGHT, VDISPLAY_FALLBACK_FPS, 1.0,
        RefreshMultiplier::X2, "satellite", "probe");
    if (!decision.available) {
        info.id = VirtualDisplayDriverId::None;
        info.installed = false;
        return info;
    }

    info.id = VirtualDisplayDriverId::CgVirtualDisplay;
    info.installed = true;
    info.versionState = DriverVersionState::Current;
    info.inDriverEncode = false;
    info.maxRefreshHz = decision.maxRefreshHz;
    return info;
}

VirtualDisplayState MacVirtualDisplayPort::startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                                               std::string& errorDetail) {
    errorDetail.clear();
    const MacVirtualDisplayProbe probe = probeMacVirtualDisplayRuntime(spec.mode.hdr10);
    const MacVirtualDisplayDecision policy = evaluateMacVirtualDisplay(
        probe, spec.mode.width > 0U ? spec.mode.width : VDISPLAY_FALLBACK_WIDTH,
        spec.mode.height > 0U ? spec.mode.height : VDISPLAY_FALLBACK_HEIGHT,
        spec.mode.streamFps > 0U ? spec.mode.streamFps : VDISPLAY_FALLBACK_FPS, 1.0,
        RefreshMultiplier::X1, "satellite", std::to_string(spec.clientSerial));
    if (!policy.available) {
        errorDetail = "CGVirtualDisplay is unavailable on this macOS version";
        return {};
    }

    const RuntimeClasses classes = resolveRuntimeClasses();
    if (!classes.allRequiredSelectors) {
        errorDetail = "CGVirtualDisplay runtime selectors are missing";
        return {};
    }

    const uint32_t rawW = spec.mode.width >= VDISPLAY_MIN_WIDTH ? spec.mode.width : policy.width;
    const uint32_t rawH =
        spec.mode.height >= VDISPLAY_MIN_HEIGHT ? spec.mode.height : policy.height;
    const uint32_t width = std::min(rawW - (rawW % 2U), 7680U);
    const uint32_t height = std::min(rawH - (rawH % 2U), 4320U);
    const uint32_t reqHz =
        spec.mode.virtualRefreshHz > 0U ? spec.mode.virtualRefreshHz : policy.selectedRefreshHz;
    const uint32_t refreshHz = snapMacRefreshHz(reqHz, policy.maxRefreshHz);
    const uint32_t serialNum =
        spec.clientSerial != 0U ? spec.clientSerial : vdisplayEdidSerial(spec.clientIdentitySlot);
    const uint32_t productId = vdisplayEdidProductId(spec.clientIdentitySlot);

    const double widthMm = REFERENCE_WIDTH_MM;
    const double heightMm =
        std::max(100.0, widthMm * static_cast<double>(height) / static_cast<double>(width));

    const std::lock_guard<TrackedMutex> lock(impl_->mtx);
    impl_->releaseLocked();

    @autoreleasepool {
        if (impl_->queue == nullptr) {
            impl_->queue =
                dispatch_queue_create("com.tinkernorth.satellite.vdisplay", DISPATCH_QUEUE_SERIAL);
        }

        id<SatelliteCGVirtualDisplayDescriptorProto> const desc =
            static_cast<id<SatelliteCGVirtualDisplayDescriptorProto>>(
                [[classes.descriptorClass alloc] init]);
        if (desc == nil) {
            errorDetail = "Failed to allocate CGVirtualDisplayDescriptor";
            return {};
        }

        const uint32_t descriptorMaxW = std::min(std::max(width, 3840U), 7680U);
        const uint32_t descriptorMaxH = std::min(std::max(height, 2160U), 4320U);
        [desc setName:@"Satellite Virtual Display"];
        [desc setMaxPixelsWide:descriptorMaxW];
        [desc setMaxPixelsHigh:descriptorMaxH];
        [desc setSizeInMillimeters:CGSizeMake(widthMm, heightMm)];
        [desc setVendorID:SATELLITE_MAC_VENDOR_ID];
        [desc setProductID:productId];
        [desc setSerialNum:serialNum];
        [desc setDispatchQueue:impl_->queue];

        if (classes.hasColorPrimaries) {
            if (spec.mode.hdr10) {
                // ITU-R BT.2020 primaries + D65 white point.
                [desc setRedPrimary:CGPointMake(0.708, 0.292)];
                [desc setGreenPrimary:CGPointMake(0.170, 0.797)];
                [desc setBluePrimary:CGPointMake(0.131, 0.046)];
                [desc setWhitePoint:CGPointMake(0.3127, 0.3290)];
            } else {
                // sRGB / ITU-R BT.709 primaries + D65 white point.
                [desc setRedPrimary:CGPointMake(0.640, 0.330)];
                [desc setGreenPrimary:CGPointMake(0.300, 0.600)];
                [desc setBluePrimary:CGPointMake(0.150, 0.060)];
                [desc setWhitePoint:CGPointMake(0.3127, 0.3290)];
            }
        }

        std::weak_ptr<Impl> weakImpl = impl_;
        [desc setTerminationHandler:^(id /*terminatedDisplay*/, id /*error*/) {
          if (const std::shared_ptr<Impl> strong = weakImpl.lock()) {
              strong->activeDisplayId.store(0U, std::memory_order_release);
          }
        }];

        id<SatelliteCGVirtualDisplayProto> const display =
            static_cast<id<SatelliteCGVirtualDisplayProto>>(
                [static_cast<id<SatelliteCGVirtualDisplayProto>>([classes.displayClass alloc])
                    initWithDescriptor:desc]);
        if (display == nil) {
            errorDetail = "CGVirtualDisplay initWithDescriptor returned nil";
            return {};
        }

        NSMutableArray* const modeList = [NSMutableArray arrayWithCapacity:3U];
        const auto addMode = [&](uint32_t hz) {
            id<SatelliteCGVirtualDisplayModeProto> const modeObj =
                static_cast<id<SatelliteCGVirtualDisplayModeProto>>(
                    [static_cast<id<SatelliteCGVirtualDisplayModeProto>>([classes.modeClass alloc])
                        initWithWidth:width
                               height:height
                          refreshRate:static_cast<double>(hz)]);
            if (modeObj != nil) [modeList addObject:modeObj];
        };
        addMode(refreshHz);
        if (refreshHz != 60U) addMode(60U);
        if (policy.maxRefreshHz >= 120U && refreshHz != 120U) addMode(120U);

        id<SatelliteCGVirtualDisplaySettingsProto> const settings =
            static_cast<id<SatelliteCGVirtualDisplaySettingsProto>>(
                [[classes.settingsClass alloc] init]);
        if (settings == nil || modeList.count == 0U) {
            errorDetail = "Failed to allocate CGVirtualDisplaySettings or modes";
            return {};
        }
        [settings setHiDPI:0U];
        [settings setModes:modeList];

        if (![display applySettings:settings]) {
            errorDetail = "CGVirtualDisplay applySettings failed";
            return {};
        }

        const uint32_t displayId = [display displayID];
        if (displayId == kCGNullDirectDisplay) {
            errorDetail = "CGVirtualDisplay returned null CGDirectDisplayID";
            return {};
        }

        impl_->display = display;
        impl_->maxPixelsWide = descriptorMaxW;
        impl_->maxPixelsHigh = descriptorMaxH;
        impl_->activeDisplayId.store(displayId, std::memory_order_release);
        impl_->state.active = true;
        impl_->state.driverId = VirtualDisplayDriverId::CgVirtualDisplay;
        impl_->state.displayId = formatMacDisplayId(displayId);
        impl_->state.width = width;
        impl_->state.height = height;
        impl_->state.refreshHz = refreshHz;
        impl_->state.hdr10 = spec.mode.hdr10 && policy.hdr10Supported;
        return impl_->state;
    }
}

bool MacVirtualDisplayPort::updateVirtualDisplayMode(const VirtualDisplayStartSpec& spec,
                                                     std::string& errorDetail) {
    errorDetail.clear();
    const MacVirtualDisplayProbe probe = probeMacVirtualDisplayRuntime(spec.mode.hdr10);
    const MacVirtualDisplayDecision policy = evaluateMacVirtualDisplay(
        probe, spec.mode.width > 0U ? spec.mode.width : VDISPLAY_FALLBACK_WIDTH,
        spec.mode.height > 0U ? spec.mode.height : VDISPLAY_FALLBACK_HEIGHT,
        spec.mode.streamFps > 0U ? spec.mode.streamFps : VDISPLAY_FALLBACK_FPS, 1.0,
        RefreshMultiplier::X1, "satellite", std::to_string(spec.clientSerial));
    if (!policy.available) {
        errorDetail = "CGVirtualDisplay is unavailable on this macOS version";
        return false;
    }

    const RuntimeClasses classes = resolveRuntimeClasses();
    if (!classes.allRequiredSelectors) {
        errorDetail = "CGVirtualDisplay runtime selectors are missing";
        return false;
    }

    const uint32_t rawW = spec.mode.width >= VDISPLAY_MIN_WIDTH ? spec.mode.width : policy.width;
    const uint32_t rawH =
        spec.mode.height >= VDISPLAY_MIN_HEIGHT ? spec.mode.height : policy.height;
    const uint32_t width = std::min(rawW - (rawW % 2U), 7680U);
    const uint32_t height = std::min(rawH - (rawH % 2U), 4320U);
    const uint32_t reqHz =
        spec.mode.virtualRefreshHz > 0U ? spec.mode.virtualRefreshHz : policy.selectedRefreshHz;
    const uint32_t refreshHz = snapMacRefreshHz(reqHz, policy.maxRefreshHz);

    const std::lock_guard<TrackedMutex> lock(impl_->mtx);
    if (impl_->display == nil || impl_->activeDisplayId.load(std::memory_order_acquire) == 0U) {
        errorDetail = "No active CGVirtualDisplay to update";
        return false;
    }
    if (width > impl_->maxPixelsWide || height > impl_->maxPixelsHigh) {
        errorDetail = "Requested mode exceeds CGVirtualDisplay descriptor bounds";
        return false;
    }
    const bool desiredHdr10 = spec.mode.hdr10 && policy.hdr10Supported;
    if (desiredHdr10 != impl_->state.hdr10) {
        // CGVirtualDisplayDescriptor color primaries (BT.2020 vs BT.709) are fixed at creation
        // time and cannot be updated via applySettings:; caller must recreate the virtual display.
        errorDetail = "HDR10 <-> SDR transition requires CGVirtualDisplay recreation";
        return false;
    }

    @autoreleasepool {
        NSMutableArray* const modeList = [NSMutableArray arrayWithCapacity:3U];
        const auto addMode = [&](uint32_t hz) {
            id<SatelliteCGVirtualDisplayModeProto> const modeObj =
                static_cast<id<SatelliteCGVirtualDisplayModeProto>>(
                    [static_cast<id<SatelliteCGVirtualDisplayModeProto>>([classes.modeClass alloc])
                        initWithWidth:width
                               height:height
                          refreshRate:static_cast<double>(hz)]);
            if (modeObj != nil) [modeList addObject:modeObj];
        };
        addMode(refreshHz);
        if (refreshHz != 60U) addMode(60U);
        if (policy.maxRefreshHz >= 120U && refreshHz != 120U) addMode(120U);

        id<SatelliteCGVirtualDisplaySettingsProto> const settings =
            static_cast<id<SatelliteCGVirtualDisplaySettingsProto>>(
                [[classes.settingsClass alloc] init]);
        if (settings == nil || modeList.count == 0U) {
            errorDetail = "Failed to allocate CGVirtualDisplaySettings or modes";
            return false;
        }
        [settings setHiDPI:0U];
        [settings setModes:modeList];

        if (![impl_->display applySettings:settings]) {
            errorDetail = "CGVirtualDisplay applySettings failed during reconfigure";
            return false;
        }

        impl_->state.width = width;
        impl_->state.height = height;
        impl_->state.refreshHz = refreshHz;
        impl_->state.hdr10 = spec.mode.hdr10 && policy.hdr10Supported;
        return true;
    }
}

void MacVirtualDisplayPort::stopVirtualDisplay() {
    const std::lock_guard<TrackedMutex> lock(impl_->mtx);
    impl_->releaseLocked();
}

VirtualDisplayState MacVirtualDisplayPort::currentState() const {
    const std::lock_guard<TrackedMutex> lock(impl_->mtx);
    VirtualDisplayState out = impl_->state;
    if (impl_->activeDisplayId.load(std::memory_order_acquire) == 0U) out.active = false;
    return out;
}

uint32_t MacVirtualDisplayPort::activeDisplayId() const noexcept {
    return impl_->activeDisplayId.load(std::memory_order_acquire);
}

bool MacVirtualDisplayPort::isOwnVirtualDisplay(uint32_t displayId) const noexcept {
    const uint32_t active = impl_->activeDisplayId.load(std::memory_order_acquire);
    return active != 0U && displayId == active;
}

} // namespace satellite::screen
