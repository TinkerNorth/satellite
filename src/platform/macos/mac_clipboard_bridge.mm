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
    if (msg.mimeType != CLIPBOARD_MIME_TEXT_PLAIN || msg.chunkTotal == 0U ||
        msg.chunkIdx >= msg.chunkTotal) {
        return;
    }
    std::string completed;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (msg.chunkIdx == 0U || msg.transferId != reassemblyTransferId_) {
            reassemblyTransferId_ = msg.transferId;
            reassemblyExpectedChunks_ = msg.chunkTotal;
            reassemblyReceivedChunks_ = 0U;
            reassemblyBuffer_.clear();
        }
        if (msg.chunkIdx != reassemblyReceivedChunks_) return;
        const std::string_view piece = msg.chunk();
        if (reassemblyBuffer_.size() + piece.size() > MAX_CLIPBOARD_UTF8_BYTES) {
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
            return;
        }
        reassemblyBuffer_.append(piece.data(), piece.size());
        reassemblyReceivedChunks_++;
        if (reassemblyReceivedChunks_ == reassemblyExpectedChunks_) {
            completed = std::move(reassemblyBuffer_);
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
        }
    }
    if (!completed.empty()) writePasteboardUtf8(completed);
}

} // namespace satellite::macos

#endif
