// SPDX-License-Identifier: LGPL-3.0-or-later
// Stand-ins for the four classes CoreGraphics has for an added monitor, which MacVirtualDisplayPort
// finds by name. While a FakeMacDisplays lives, the program's own NSClassFromString hands them out,
// and no Mac gets a monitor. For the one test program that includes this.
#pragma once

#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>

#include <cstdint>

@interface FakeDisplayMode : NSObject
@property(nonatomic, readonly) uint32_t width;
@property(nonatomic, readonly) uint32_t height;
@property(nonatomic, readonly) double refreshRate;
- (instancetype)initWithWidth:(uint32_t)width
                       height:(uint32_t)height
                  refreshRate:(double)refreshRate;
@end

@implementation FakeDisplayMode
- (instancetype)initWithWidth:(uint32_t)width
                       height:(uint32_t)height
                  refreshRate:(double)refreshRate {
    self = [super init];
    if (self != nil) {
        _width = width;
        _height = height;
        _refreshRate = refreshRate;
    }
    return self;
}
@end

@interface FakeDisplaySettings : NSObject
@property(nonatomic) uint32_t hiDPI;
@property(nonatomic, copy) NSArray<FakeDisplayMode*>* modes;
@end

@implementation FakeDisplaySettings
@end

@interface FakeDisplayDescriptor : NSObject
@property(nonatomic, copy) NSString* name;
@property(nonatomic) uint32_t maxPixelsWide;
@property(nonatomic) uint32_t maxPixelsHigh;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) uint32_t vendorID;
@property(nonatomic) uint32_t productID;
@property(nonatomic) uint32_t serialNum;
@property(nonatomic, strong) dispatch_queue_t dispatchQueue;
@property(nonatomic, copy) void (^terminationHandler)(id, id);
@property(nonatomic) CGPoint redPrimary;
@property(nonatomic) CGPoint greenPrimary;
@property(nonatomic) CGPoint bluePrimary;
@property(nonatomic) CGPoint whitePoint;
@end

@implementation FakeDisplayDescriptor
@end

@interface FakeDisplay : NSObject
@property(nonatomic, readonly) FakeDisplayDescriptor* descriptor;
@property(nonatomic, readonly) FakeDisplaySettings* settings;
- (instancetype)initWithDescriptor:(id)descriptor;
- (BOOL)applySettings:(id)settings;
- (uint32_t)displayID;
@end

namespace satellite::test {

class FakeMacDisplays {
  public:
    // What the next monitor does.
    bool isMade = true;
    bool takesSettings = true;
    uint32_t displayId = 77U;
    // The one that was made last; nil once nobody holds it.
    __weak FakeDisplay* display = nil;

    FakeMacDisplays() { current() = this; }
    ~FakeMacDisplays() { current() = nullptr; }
    FakeMacDisplays(const FakeMacDisplays&) = delete;
    FakeMacDisplays& operator=(const FakeMacDisplays&) = delete;

    static FakeMacDisplays*& current() {
        static FakeMacDisplays* one = nullptr;
        return one;
    }

    static Class standInFor(NSString* name) {
        if (current() == nullptr) return Nil;
        if ([name isEqualToString:@"CGVirtualDisplay"]) return [FakeDisplay class];
        if ([name isEqualToString:@"CGVirtualDisplayDescriptor"]) {
            return [FakeDisplayDescriptor class];
        }
        if ([name isEqualToString:@"CGVirtualDisplaySettings"]) return [FakeDisplaySettings class];
        if ([name isEqualToString:@"CGVirtualDisplayMode"]) return [FakeDisplayMode class];
        return Nil;
    }
};

} // namespace satellite::test

@implementation FakeDisplay
- (instancetype)initWithDescriptor:(id)descriptor {
    self = [super init];
    auto* const displays = satellite::test::FakeMacDisplays::current();
    if (self == nil || displays == nullptr || !displays->isMade) return nil;
    _descriptor = descriptor;
    displays->display = self;
    return self;
}
- (BOOL)applySettings:(id)settings {
    const auto* const displays = satellite::test::FakeMacDisplays::current();
    if (displays == nullptr || !displays->takesSettings) return NO;
    _settings = settings;
    return YES;
}
- (uint32_t)displayID {
    const auto* const displays = satellite::test::FakeMacDisplays::current();
    return displays == nullptr ? kCGNullDirectDisplay : displays->displayId;
}
@end

// Foundation's, but for the classes a test stands in for. A program's own calls come here first.
Class NSClassFromString(NSString* name) {
    const Class standIn = satellite::test::FakeMacDisplays::standInFor(name);
    if (standIn != Nil) return standIn;
    static auto* const foundations =
        reinterpret_cast<Class (*)(NSString*)>(dlsym(RTLD_NEXT, "NSClassFromString"));
    return foundations(name);
}
