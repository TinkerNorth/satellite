// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows IVirtualDisplayPool + IVirtualDisplayPort backed directly by the
// self-contained SatelliteDisplay UMDF2 IddCx 1.10 driver (Protocol 1.2) with
// automatic lease-keeping and graceful fallback to installed 3rd-party VDDs.
// Uses a single leaf TrackedMutex("vdisplay.pool") (replacing win.vdisplay.broker).
#pragma once

#ifdef _WIN32

#include "core/screen/satdisplay_protocol.h"
#include "core/screen/virtual_display_pool.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/satdisplay_control_device.h"
#include "platform/windows/screen/satdisplay_ring_reader.h"
#include "platform/windows/screen/third_party_vdd.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::win {

class WinVirtualDisplayPool final : public IVirtualDisplayPool, public IVirtualDisplayPort {
  public:
    explicit WinVirtualDisplayPool(uint32_t configuredMaxDisplays = 4U);
    ~WinVirtualDisplayPool() override;
    WinVirtualDisplayPool(const WinVirtualDisplayPool&) = delete;
    WinVirtualDisplayPool& operator=(const WinVirtualDisplayPool&) = delete;

    // ---- IVirtualDisplayPool ---------------------------------------------------
    VirtualDisplayDriverInfo probeDriver() override;
    uint32_t maxDisplays() const noexcept override { return maxDisplays_; }
    VirtualDisplayHandle acquire(const VirtualDisplayAcquireSpec& spec,
                                 VirtualDisplayHandleInfo& outInfo,
                                 std::string& errorDetail) override;
    bool updateMode(VirtualDisplayHandle handle, const VirtualDisplayAcquireSpec& spec,
                    VirtualDisplayHandleInfo& outInfo, std::string& errorDetail) override;
    void release(VirtualDisplayHandle handle) override;
    std::optional<VirtualDisplayHandleInfo> info(VirtualDisplayHandle handle) const override;
    std::vector<VirtualDisplayHandleInfo> activeDisplays() const override;

    // Opens a zero-copy GPU frame ring on `device` for an active SatelliteDisplay
    // handle (`IOCTL_FRAMES_OPEN` -> `satdisplay::RingReader`). Returns nullptr if
    // the display is not backed by SatelliteDisplay or is not yet shown by DWM.
    std::unique_ptr<satdisplay::RingReader>
    openFrameRing(VirtualDisplayHandle handle, ID3D11Device& device, std::string& errorDetail);

    // ---- IVirtualDisplayPort (single-display compatibility bridge) -------------
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override;
    bool updateVirtualDisplayMode(const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    void stopVirtualDisplay() override;
    VirtualDisplayState currentState() const override;

    VirtualDisplayHandle primarySingleHandle() const noexcept;

  private:
    struct Entry {
        VirtualDisplayHandle handle = INVALID_VIRTUAL_DISPLAY_HANDLE;
        bool isSatdisplay = false;
        uint64_t leaseId = 0ULL;
        uint64_t stableDisplayId = 0ULL;
        satdisplay::Capability capability{};
        uint32_t leaseTimeoutMs = 30'000U;
        VirtualDisplayHandleInfo info{};
    };

    void ensureLeaseKeeperRunningLocked();
    void stopLeaseKeeper() noexcept;
    void leaseKeeperLoop();
    static std::string resolveOsDisplayId(uint32_t luidLow, int32_t luidHigh, uint32_t targetId);

    const uint32_t maxDisplays_;
    mutable TrackedMutex mtx_{"vdisplay.pool"};
    std::condition_variable_any keeperCv_;
    std::map<VirtualDisplayHandle, Entry> entries_;
    VirtualDisplayHandle nextHandle_ = 1ULL;
    std::atomic<uint64_t> nextStableSeq_{1ULL};
    VirtualDisplayHandle compatHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
    ThirdPartyVddManager thirdParty_;
    bool thirdPartyActive_ = false;
    bool keeperStop_ = false;
    std::thread keeperThread_;
};

} // namespace satellite::screen::win

#endif
