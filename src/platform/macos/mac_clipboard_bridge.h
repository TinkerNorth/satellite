// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS NSPasteboard clipboard bridge for Protocol v7 MSG_CLIPBOARD (0x001F).
// Respects org.nspasteboard.ConcealedType / TransientType and caps payloads at 64 KiB.
#pragma once

#include "core/tracked_mutex.h"
#include "core/types.h"

#include <cstdint>
#include <mutex>
#include <string>

namespace satellite::macos {

class MacClipboardBridge {
  public:
    static constexpr size_t MAX_CLIPBOARD_UTF8_BYTES = 65536U;

    void onClientClipboard(uint32_t token, const ClipboardMessage& msg);

  private:
    static void writePasteboardUtf8(const std::string& utf8);

    TrackedMutex mtx_{"mac.clipboard"};
    uint32_t reassemblyTransferId_ = 0;
    uint16_t reassemblyExpectedChunks_ = 0;
    uint16_t reassemblyReceivedChunks_ = 0;
    std::string reassemblyBuffer_;
};

} // namespace satellite::macos
