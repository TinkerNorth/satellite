// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/macos/screen/mac_keep_awake_port.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

namespace satellite::screen {

void MacKeepAwakePort::hold(bool awake) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (awake) {
        if (held_.load(std::memory_order_relaxed)) return;
        IOPMAssertionID id = kIOPMNullAssertionID;
        const IOReturn status =
            IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                        kIOPMAssertionLevelOn, CFSTR("Satellite screen"), &id);
        if (status == kIOReturnSuccess) {
            assertionId_ = id;
            held_.store(true, std::memory_order_release);
        }
        return;
    }
    if (!held_.load(std::memory_order_relaxed)) return;
    const IOReturn released = IOPMAssertionRelease(assertionId_);
    if (released == kIOReturnSuccess || released == kIOReturnNotFound) {
        assertionId_ = kIOPMNullAssertionID;
        held_.store(false, std::memory_order_release);
    }
}

} // namespace satellite::screen
