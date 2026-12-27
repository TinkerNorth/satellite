// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS IDisplayTopologyPort: enumerates active physical and virtual displays
// via CGGetActiveDisplayList with privacy-safe opaque IDs (`disp:<hash>`) and
// generic client labels (`Display N`), maps opaque IDs back to CGDirectDisplayID
// for multi-monitor `screenPhysicalDisplayId` targeting, and honestly reports
// `supportsBlankingPhysical() == false` on macOS.
#pragma once

#include "core/screen/virtual_display_port.h"
#include "platform/macos/screen/mac_vdisplay.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen {

// Enumerates all active CoreGraphics displays, ordered primary-first, with
// privacy-safe opaque IDs and owner-visible friendly names.
std::vector<DisplayDescriptor> enumerateMacDisplays(uint32_t activeVirtualDisplayId = 0U);

// Resolves a privacy-safe opaque display ID (`disp:<hex>`) back to an active
// CGDirectDisplayID, or std::nullopt if no active display matches.
std::optional<uint32_t> findMacDisplayByOpaqueId(std::string_view opaqueId);

class MacDisplayTopologyPort final : public IDisplayTopologyPort {
  public:
    explicit MacDisplayTopologyPort(std::shared_ptr<MacVirtualDisplayPort> vdisplay = nullptr);
    ~MacDisplayTopologyPort() override = default;
    MacDisplayTopologyPort(const MacDisplayTopologyPort&) = delete;
    MacDisplayTopologyPort& operator=(const MacDisplayTopologyPort&) = delete;

    std::vector<DisplayDescriptor> listDisplays() override;
    bool supportsBlankingPhysical() const noexcept override { return false; }
    bool blankPhysicalMonitors(const std::string& virtualDisplayId,
                               std::string& errorDetail) override;
    bool restorePhysicalMonitors(std::string& errorDetail) override;
    bool recoverFromDirtyJournalOnStartup(std::string& errorDetail) override;
    bool physicalMonitorsBlanked() const noexcept override { return false; }

  private:
    std::shared_ptr<MacVirtualDisplayPort> vdisplay_;
};

} // namespace satellite::screen
