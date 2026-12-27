// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-free shared-memory IPC bridge inside SatelliteVDisplay.dll.
// Reuses src/core/screen/vdisplay_wire.h verbatim so control-block seqlocks,
// SPSC AU ring, and cursor section match satellite.exe byte-for-byte.
#pragma once

#include "DeviceContext.h"
#include "core/screen/vdisplay_wire.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <thread>

namespace satellite::vdisplay {

// Host heartbeat expiry threshold (5 seconds). If the broker/host stalls while
// still keeping the device handle open, the watchdog departs the monitor cleanly.
inline constexpr uint64_t HEARTBEAT_WATCHDOG_TIMEOUT_US = 5'000'000ULL;

class SharedMemoryBridge {
  public:
    SharedMemoryBridge() noexcept;
    ~SharedMemoryBridge();
    SharedMemoryBridge(const SharedMemoryBridge&) = delete;
    SharedMemoryBridge& operator=(const SharedMemoryBridge&) = delete;

    NTSTATUS attach(const VDisplayAttachIpcRequest& req, uint32_t capabilitiesMask,
                    DeviceContext* ownerCtx) noexcept;
    void detach() noexcept;

    bool attached() const noexcept { return attached_.load(std::memory_order_acquire); }

    bool readLatestOrder(satellite::screen::VDisplayOrderSnapshot& out) const noexcept;
    void publishStatus(const satellite::screen::VDisplayStatusSnapshot& snap) noexcept;

    bool publishAccessUnit(const satellite::screen::VDisplayAuSlotHeader& hdr,
                           std::span<const uint8_t> payload) noexcept;

    void notifySurfaceReady() noexcept;

    bool publishCursor(const satellite::screen::VDisplayCursorSnapshot& meta,
                       std::span<const uint8_t> shapeBytes) noexcept;

    HANDLE orderEvent() const noexcept { return orderEvent_; }
    uint64_t qpcFrequency() const noexcept { return qpcFreq_; }
    uint64_t nowQpcUs() const noexcept;

  private:
    void heartbeatWatchdogLoop();
    void closeHandles() noexcept;

    DeviceContext* ownerCtx_ = nullptr;
    std::atomic<bool> attached_{false};
    std::atomic<bool> stopWatchdog_{false};
    std::thread watchdogThread_;
    HANDLE watchdogStopEvent_ = nullptr;

    HANDLE controlSection_ = nullptr;
    HANDLE auRingSection_ = nullptr;
    HANDLE cursorSection_ = nullptr;
    HANDLE orderEvent_ = nullptr;
    HANDLE auReadyEvent_ = nullptr;
    HANDLE cursorEvent_ = nullptr;

    satellite::screen::VDisplayControlBlock* controlView_ = nullptr;
    uint8_t* auRingView_ = nullptr;
    size_t auRingBytes_ = 0U;
    uint8_t* cursorView_ = nullptr;

    uint64_t qpcFreq_ = 0ULL;
    uint64_t lastObservedHostHeartbeatUs_ = 0ULL;
    uint64_t lastHeartbeatChangeQpcUs_ = 0ULL;
};

} // namespace satellite::vdisplay
