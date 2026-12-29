// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows screen host port factory (mirrors linux_screen_host and mac_screen_host).
#pragma once

#include "core/screen/shared_screen_ports.h"

namespace satellite::screen::win {

NativeOwnedScreenPorts makeWindowsScreenPorts(ILogPort* log);

} // namespace satellite::screen::win
