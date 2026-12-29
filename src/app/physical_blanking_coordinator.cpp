// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/physical_blanking_coordinator.h"

namespace satellite::screen {

PhysicalBlankingCoordinator::RestoreOutcome PhysicalBlankingCoordinator::runRestoreOffLock(
    IPicturePort& picturePort, IDisplayTopologyPort& topologyPort,
    const std::function<void(const std::function<void()>&)>& runOnPort) {
    RestoreOutcome out;
    if (runOnPort) {
        runOnPort([&] { out.picOk = picturePort.restorePhysicalDisplays(); });
        runOnPort([&] { out.topoOk = topologyPort.restorePhysicalMonitors(out.error); });
    } else {
        out.picOk = picturePort.restorePhysicalDisplays();
        out.topoOk = topologyPort.restorePhysicalMonitors(out.error);
    }
    out.stillBlanked = topologyPort.physicalMonitorsBlanked();
    return out;
}

} // namespace satellite::screen
