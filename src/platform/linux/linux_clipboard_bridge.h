// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux clipboard bridge for Protocol v7 MSG_CLIPBOARD (0x001F).
// Supports Wayland (wl-copy) and X11 (xclip/xsel) with a 64 KiB UTF-8 cap.
// Subprocess execution runs on a dedicated 0-Hz-idle worker thread with
// O_CLOEXEC pipes, /dev/null stdio redirection, SIGPIPE protection, and a
// bounded 500 ms wait so ThreadRole::Background/Maintenance never blocks.
#pragma once

#include "core/tracked_mutex.h"
#include "core/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <string>
#include <thread>

namespace satellite::linuxos {

class LinuxClipboardBridge {
  public:
    static constexpr size_t MAX_CLIPBOARD_UTF8_BYTES = 65536U;

    LinuxClipboardBridge() = default;
    ~LinuxClipboardBridge();
    LinuxClipboardBridge(const LinuxClipboardBridge&) = delete;
    LinuxClipboardBridge& operator=(const LinuxClipboardBridge&) = delete;

    void stop();
    void onClientClipboard(uint32_t token, const ClipboardMessage& msg);

  private:
    void workerLoop();
    static bool writeClipboardText(const std::string& utf8);

    TrackedMutex mtx_{"linux.clipboard"};
    std::condition_variable_any cv_;
    uint32_t reassemblyTransferId_ = 0;
    uint16_t reassemblyExpectedChunks_ = 0;
    uint16_t reassemblyReceivedChunks_ = 0;
    std::string reassemblyBuffer_;
    std::string pendingUtf8_;
    bool hasPending_ = false;
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace satellite::linuxos
