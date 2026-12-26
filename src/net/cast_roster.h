// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast devices this PC has met, and what the rest of the program and its clients know
// them by. A device's own identifier stays behind this.
#pragma once

#include "core/screen/cast_port.h"
#include "net/cast_directory.h"

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace satellite::cast {

// "cast:" and 16 hex digits: the same for a device on every run of this PC, another one on
// every other PC, and a one-way street from the device's own identifier.
std::string castTarget(std::string_view machineId, std::string_view deviceId);

class CastRoster {
  public:
    explicit CastRoster(std::string machineId) : machineId_(std::move(machineId)) {}

    // These are around now, and those in use may not be forgotten.
    std::vector<screen::CastDevice> meet(const std::vector<AnnouncedDevice>& around,
                                         const std::set<screen::CastRef>& inUse);
    // As it was last seen, also when it is not around now; null when it is not known.
    const AnnouncedDevice* find(screen::CastRef device) const;

  private:
    std::string machineId_;
    std::map<screen::CastRef, AnnouncedDevice> known_;
    std::map<std::string, screen::CastRef> refs_; // by the device's own identifier
    screen::CastRef last_ = 0;
};

} // namespace satellite::cast
