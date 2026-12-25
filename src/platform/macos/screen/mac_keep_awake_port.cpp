// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/macos/screen/mac_keep_awake_port.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

namespace satellite::screen {

void MacKeepAwakePort::hold(bool awake) {
    if (awake) {
        if (held_) return;
        IOPMAssertionID id = kIOPMNullAssertionID;
        const IOReturn status =
            IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                        kIOPMAssertionLevelOn, CFSTR("Satellite screen"), &id);
        if (status == kIOReturnSuccess) {
            assertionId_ = id;
            held_ = true;
        }
        return;
    }
    if (!held_) return;
    const IOReturn released = IOPMAssertionRelease(assertionId_);
    if (released == kIOReturnSuccess || released == kIOReturnNotFound) {
        assertionId_ = kIOPMNullAssertionID;
        held_ = false;
    }
}

} // namespace satellite::screen
