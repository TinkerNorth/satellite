// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "login_item.h"
#include "globals.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <ServiceManagement/ServiceManagement.h>

#include <string>

namespace satellite::macos {

namespace {

bool isSignedAppBundle() {
    NSBundle* bundle = [NSBundle mainBundle];
    if (bundle == nil || bundle.bundleIdentifier == nil) return false;
    if (![[bundle.bundlePath pathExtension] isEqualToString:@"app"]) return false;

    SecCodeRef selfCode = nullptr;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &selfCode) != errSecSuccess || selfCode == nullptr) {
        return false;
    }

    const OSStatus valid = SecCodeCheckValidity(selfCode, kSecCSDefaultFlags, nullptr);
    bool signedNonAdhoc = false;
    if (valid == errSecSuccess) {
        CFDictionaryRef info = nullptr;
        if (SecCodeCopySigningInformation(selfCode, kSecCSSigningInformation, &info) ==
                errSecSuccess &&
            info != nullptr) {
            const void* rawFlags = CFDictionaryGetValue(info, kSecCodeInfoFlags);
            if (rawFlags != nullptr && CFGetTypeID(rawFlags) == CFNumberGetTypeID()) {
                uint32_t flags = 0;
                if (CFNumberGetValue(static_cast<CFNumberRef>(rawFlags), kCFNumberSInt32Type,
                                     &flags) != 0) {
                    signedNonAdhoc = (flags & static_cast<uint32_t>(kSecCodeSignatureAdhoc)) == 0U;
                }
            }
            CFRelease(info);
        }
    }
    CFRelease(selfCode);
    return signedNonAdhoc;
}

} // namespace

bool canUseMainAppLoginItem() {
    if (@available(macOS 13.0, *)) { return isSignedAppBundle(); }
    return false;
}

bool setMainAppLoginItem(bool enable) {
    if (!canUseMainAppLoginItem()) return false;
    if (@available(macOS 13.0, *)) {
        SMAppService* service = [SMAppService mainAppService];
        if (service == nil) return false;
        NSError* error = nil;
        if (enable) {
            if (service.status == SMAppServiceStatusEnabled) return true;
            if ([service registerAndReturnError:&error]) return true;
            if (error != nil && error.code == kSMErrorAlreadyRegistered) return true;
            logMsg(LogLevel::WARN, "config",
                   std::string("SMAppService register failed (falling back to LaunchAgent): ") +
                       (error != nil ? error.localizedDescription.UTF8String : "unknown error"));
            return false;
        }
        if (service.status == SMAppServiceStatusNotRegistered ||
            service.status == SMAppServiceStatusNotFound) {
            return true;
        }
        if ([service unregisterAndReturnError:&error]) return true;
        if (error != nil && error.code == kSMErrorJobNotFound) return true;
        logMsg(LogLevel::WARN, "config",
               std::string("SMAppService unregister failed (falling back to LaunchAgent): ") +
                   (error != nil ? error.localizedDescription.UTF8String : "unknown error"));
        return false;
    }
    return false;
}

bool getMainAppLoginItem(bool& outEnabled) {
    if (!canUseMainAppLoginItem()) return false;
    if (@available(macOS 13.0, *)) {
        SMAppService* service = [SMAppService mainAppService];
        if (service == nil) return false;
        const SMAppServiceStatus st = service.status;
        outEnabled = (st == SMAppServiceStatusEnabled || st == SMAppServiceStatusRequiresApproval);
        return true;
    }
    return false;
}

} // namespace satellite::macos
