// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux multi-output IVirtualDisplayPool managing up to 4 concurrent compositor
// virtual displays (KWin/Mutter/Hyprland/Sway/Gamescope).
#pragma once

#include "core/screen/virtual_display_pool.h"
#include "core/tracked_mutex.h"
#include "platform/linux/screen/linux_vdisplay.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace satellite::screen::linuxos {

class LinuxVirtualDisplayPool final : public IVirtualDisplayPool {
  public:
    explicit LinuxVirtualDisplayPool(uint32_t maxDisplays = 4U);
    ~LinuxVirtualDisplayPool() override;
    LinuxVirtualDisplayPool(const LinuxVirtualDisplayPool&) = delete;
    LinuxVirtualDisplayPool& operator=(const LinuxVirtualDisplayPool&) = delete;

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

    uint32_t pipeWireNodeIdFor(VirtualDisplayHandle handle) const noexcept;

  private:
    struct Slot {
        std::unique_ptr<LinuxVirtualDisplayPort> port;
        VirtualDisplayHandleInfo info;
    };

    const uint32_t maxDisplays_;
    mutable TrackedMutex mtx_{"linux.vdisplay.pool"};
    std::map<VirtualDisplayHandle, Slot> slots_;
    VirtualDisplayHandle nextHandle_ = 1ULL;
    LinuxVirtualDisplayPort probePort_;
};

} // namespace satellite::screen::linuxos
