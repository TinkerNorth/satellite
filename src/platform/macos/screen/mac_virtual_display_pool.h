// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS multi-display IVirtualDisplayPool managing up to 4 concurrent
// runtime-probed CGVirtualDisplay instances.
#pragma once

#include "core/screen/virtual_display_pool.h"
#include "core/tracked_mutex.h"
#include "platform/macos/screen/mac_vdisplay.h"

#include <cstdint>
#include <map>
#include <memory>

namespace satellite::screen {

class MacVirtualDisplayPool final : public IVirtualDisplayPool {
  public:
    explicit MacVirtualDisplayPool(uint32_t maxDisplays = 4U);
    ~MacVirtualDisplayPool() override;
    MacVirtualDisplayPool(const MacVirtualDisplayPool&) = delete;
    MacVirtualDisplayPool& operator=(const MacVirtualDisplayPool&) = delete;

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

    uint32_t cgDisplayIdFor(VirtualDisplayHandle handle) const noexcept;

  private:
    struct Slot {
        std::unique_ptr<MacVirtualDisplayPort> port;
        VirtualDisplayHandleInfo info;
    };

    const uint32_t maxDisplays_;
    mutable TrackedMutex mtx_{"mac.vdisplay.pool"};
    std::map<VirtualDisplayHandle, Slot> slots_;
    VirtualDisplayHandle nextHandle_ = 1ULL;
    MacVirtualDisplayPort probePort_;
};

} // namespace satellite::screen
