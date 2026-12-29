// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef __APPLE__
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/mac_clipboard_bridge.h"

#import <AppKit/AppKit.h>

namespace satellite::macos {

void MacClipboardBridge::writePasteboardUtf8(const std::string& utf8) {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        if (pb == nil) return;
        NSString* str = [[NSString alloc] initWithBytes:utf8.data()
                                                 length:utf8.size()
                                               encoding:NSUTF8StringEncoding];
        if (str == nil) return;
        [pb clearContents];
        [pb setString:str forType:NSPasteboardTypeString];
    }
}

void MacClipboardBridge::onClientClipboard(uint32_t /*token*/, const ClipboardMessage& msg) {
    std::optional<std::string> completed;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        completed = reassembler_.push(msg);
    }
    if (completed && !completed->empty()) writePasteboardUtf8(*completed);
}

} // namespace satellite::macos

#endif
