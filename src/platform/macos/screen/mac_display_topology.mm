// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_display_topology.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace satellite::screen {

namespace {

constexpr uint32_t SATELLITE_MAC_VENDOR_ID = 0x5341U;
constexpr uint32_t MAX_ACTIVE_DISPLAYS = 32U;

struct ScreenMeta {
    std::string friendlyName;
    bool hdr10 = false;
};

ScreenMeta queryScreenMetaForDisplay(CGDirectDisplayID displayId) {
    ScreenMeta out;
    @autoreleasepool {
        // NSScreen queries AppKit screen metadata safely on any thread as long as
        // we fall back cleanly when no GUI window server session is attached.
        NSArray<NSScreen*>* const screens = [NSScreen screens];
        for (NSScreen* screen in screens) {
            NSNumber* const num = screen.deviceDescription[@"NSScreenNumber"];
            if (num == nil || static_cast<CGDirectDisplayID>([num unsignedIntValue]) != displayId) {
                continue;
            }
            NSString* const localized = screen.localizedName;
            if (localized != nil) {
                const char* const utf8 = [localized UTF8String];
                if (utf8 != nullptr && utf8[0] != '\0') out.friendlyName = utf8;
            }
            if (screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.0) {
                out.hdr10 = true;
            }
            break;
        }
    }
    if (!out.hdr10) {
        CGColorSpaceRef const cs = CGDisplayCopyColorSpace(displayId);
        if (cs != nullptr) {
            if (CGColorSpaceIsWideGamutRGB(cs) && isAppleSiliconMac()) { out.hdr10 = true; }
            CFRelease(cs);
        }
    }
    return out;
}

} // namespace

std::vector<DisplayDescriptor> enumerateMacDisplays(uint32_t activeVirtualDisplayId) {
    std::vector<DisplayDescriptor> out;
    std::array<CGDirectDisplayID, MAX_ACTIVE_DISPLAYS> ids{};
    uint32_t count = 0U;
    if (CGGetActiveDisplayList(MAX_ACTIVE_DISPLAYS, ids.data(), &count) != kCGErrorSuccess ||
        count == 0U) {
        return out;
    }

    const CGDirectDisplayID mainId = CGMainDisplayID();
    std::vector<CGDirectDisplayID> ordered(ids.begin(), ids.begin() + count);
    std::stable_sort(ordered.begin(), ordered.end(),
                     [mainId](CGDirectDisplayID a, CGDirectDisplayID b) noexcept {
                         if (a == mainId) return true;
                         if (b == mainId) return false;
                         return a < b;
                     });

    size_t displayNum = 0U;
    for (const CGDirectDisplayID did : ordered) {
        CGDisplayModeRef const mode = CGDisplayCopyDisplayMode(did);
        if (mode == nullptr) continue;
        const auto pixelW = static_cast<uint32_t>(CGDisplayModeGetPixelWidth(mode));
        const auto pixelH = static_cast<uint32_t>(CGDisplayModeGetPixelHeight(mode));
        const double rate = CGDisplayModeGetRefreshRate(mode);
        CGDisplayModeRelease(mode);
        if (pixelW < 2U || pixelH < 2U) continue;

        ++displayNum;
        DisplayDescriptor desc;
        desc.id = formatMacDisplayId(did);
        desc.label = "Display " + std::to_string(displayNum);
        const ScreenMeta meta = queryScreenMetaForDisplay(did);
        desc.friendlyName = meta.friendlyName.empty() ? desc.label : meta.friendlyName;
        desc.width = pixelW - (pixelW % 2U);
        desc.height = pixelH - (pixelH % 2U);
        desc.refreshHz =
            (rate > 1.0 && rate <= 480.0) ? static_cast<uint32_t>(std::lround(rate)) : 60U;
        desc.primary = (did == mainId);
        desc.isVirtual = (activeVirtualDisplayId != 0U && did == activeVirtualDisplayId) ||
                         (CGDisplayVendorNumber(did) == SATELLITE_MAC_VENDOR_ID);
        desc.hdr10 = meta.hdr10 || (desc.isVirtual && isAppleSiliconMac());
        out.push_back(std::move(desc));
    }
    return out;
}

std::optional<uint32_t> findMacDisplayByOpaqueId(std::string_view opaqueId) {
    if (opaqueId.empty()) return std::nullopt;
    std::array<CGDirectDisplayID, MAX_ACTIVE_DISPLAYS> ids{};
    uint32_t count = 0U;
    if (CGGetActiveDisplayList(MAX_ACTIVE_DISPLAYS, ids.data(), &count) != kCGErrorSuccess) {
        return std::nullopt;
    }
    for (uint32_t i = 0U; i < count; ++i) {
        if (formatMacDisplayId(ids[i]) == opaqueId) return ids[i];
    }
    return std::nullopt;
}

MacDisplayTopologyPort::MacDisplayTopologyPort(std::shared_ptr<MacVirtualDisplayPort> vdisplay)
    : vdisplay_(std::move(vdisplay)) {}

std::vector<DisplayDescriptor> MacDisplayTopologyPort::listDisplays() {
    const uint32_t activeVd = vdisplay_ ? vdisplay_->activeDisplayId() : 0U;
    return enumerateMacDisplays(activeVd);
}

bool MacDisplayTopologyPort::blankPhysicalMonitors(const std::string& /*virtualDisplayId*/,
                                                   std::string& errorDetail) {
    errorDetail = "Physical monitor blanking is not supported on macOS";
    return false;
}

bool MacDisplayTopologyPort::restorePhysicalMonitors(std::string& errorDetail) {
    errorDetail.clear();
    return true;
}

bool MacDisplayTopologyPort::recoverFromDirtyJournalOnStartup(std::string& errorDetail) {
    errorDetail.clear();
    return true;
}

} // namespace satellite::screen
