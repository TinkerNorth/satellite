// SPDX-License-Identifier: LGPL-3.0-or-later

// Factory wiring real Linux screen, sound, apps, and keep-awake ports into
// ScreenHostPorts without touching non-Linux builds.
#pragma once

#include "core/screen/shared_screen_ports.h"

namespace satellite::screen::linuxos {

NativeOwnedScreenPorts makeLinuxScreenPorts(ScreenHostCallbacks callbacks);

} // namespace satellite::screen::linuxos
