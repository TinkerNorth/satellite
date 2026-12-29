// SPDX-License-Identifier: LGPL-3.0-or-later

// Bidirectional Windows clipboard bridge for Protocol v7 MSG_CLIPBOARD (0x001F).
// Runs a dedicated hidden STA message-only window thread for CF_UNICODETEXT +
// AddClipboardFormatListener with SHA-256 echo suppression and a 64 KiB cap.
#pragma once

#include "core/tracked_mutex.h"
#include "core/types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace satellite::win {

class WinClipboardBridge {
  public:
    static constexpr size_t MAX_CLIPBOARD_UTF8_BYTES = 65536U;
    using HostClipboardChangedFn = std::function<void(const std::string& utf8)>;

    explicit WinClipboardBridge(HostClipboardChangedFn onHostChanged = {});
    ~WinClipboardBridge();
    WinClipboardBridge(const WinClipboardBridge&) = delete;
    WinClipboardBridge& operator=(const WinClipboardBridge&) = delete;

    void start();
    void stop();

    // Accepts a reassembled or chunked MSG_CLIPBOARD frame from a client.
    void onClientClipboard(uint32_t token, const ClipboardMessage& msg);

  private:
    void staLoop();
    void applyPendingToSystemClipboard();
    void handleHostClipboardUpdate();
    static std::array<uint8_t, 32> hashUtf8(const std::string& utf8) noexcept;

    HostClipboardChangedFn onHostChanged_;
    TrackedMutex mtx_{"win.clipboard"};
    // Chunk reassembly buffer keyed by active transferId.
    uint32_t reassemblyTransferId_ = 0;
    uint16_t reassemblyExpectedChunks_ = 0;
    uint16_t reassemblyReceivedChunks_ = 0;
    std::string reassemblyBuffer_;
    // Pending host write queued for the STA window thread.
    std::string pendingWriteUtf8_;
    bool hasPendingWrite_ = false;
    std::array<uint8_t, 32> lastInjectedHash_{};
    bool hasLastInjectedHash_ = false;

    std::atomic<bool> running_{false};
    std::atomic<uintptr_t> hwnd_{0};
    std::thread staThread_;
};

} // namespace satellite::win
