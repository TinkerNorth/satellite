// SPDX-License-Identifier: LGPL-3.0-or-later

// Builds the macOS screen host ports for main.mm: synthetic or pattern sources
// on -dev request, real ScreenCaptureKit/VideoToolbox/CoreAudio/Apps/KeepAwake
// otherwise.
#pragma once

#include "app/screen_host.h"

namespace satellite::screen {

ScreenHostPorts makeMacScreenHostPorts(std::unique_ptr<ICastPort> cast = nullptr,
                                       ILogPort* log = nullptr);

} // namespace satellite::screen
