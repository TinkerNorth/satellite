// SPDX-License-Identifier: LGPL-3.0-or-later

// Factory wiring real Linux screen, sound, apps, and keep-awake ports into
// ScreenHostPorts without touching non-Linux builds.
#pragma once

#include "app/screen_host.h"

#include <memory>

namespace satellite::screen::linuxos {

struct LinuxOwnedScreenPorts {
    std::unique_ptr<IPicturePort> picture;
    std::unique_ptr<ISoundPort> sound;
    std::unique_ptr<IAppsPort> apps;
    std::unique_ptr<ICastPort> cast;
    std::unique_ptr<IKeepAwakePort> keepAwake;
    std::unique_ptr<IVirtualDisplayPort> virtualDisplay;
    std::unique_ptr<IDisplayTopologyPort> topology;
    std::unique_ptr<IVirtualDisplayPool> virtualDisplayPool;
    EncodePoolFactories encodePoolFactories;
};

LinuxOwnedScreenPorts makeLinuxScreenPorts(ScreenHostCallbacks callbacks);

} // namespace satellite::screen::linuxos
