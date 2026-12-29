// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "adapters/screen/desktop_only.h"
#include "core/screen/shared_screen_ports.h"

#include <memory>

namespace satellite::screen {

// macOS production builds construct native ports via makeMacScreenHostPorts() in
// platform/macos/screen/mac_screen_host.mm (which handles pattern mode & ARC).
// ScreenHostPorts::make(false) stays inert here so headless/non-ObjC++ tests keep
// deterministic PictureReason::NotOnThisSystem without linking ScreenCaptureKit.
inline NativeOwnedScreenPorts makeNativeScreenPorts(ILogPort* /*log*/,
                                                    const ScreenHostCallbacks& /*callbacks*/) {
    NativeOwnedScreenPorts out;
    out.picture = std::make_unique<NoPicture>();
    out.sound = std::make_unique<NoSound>();
    out.apps = std::make_unique<DesktopOnly>();
    out.cast = std::make_unique<NoCast>();
    out.keepAwake = std::make_unique<NoKeepAwake>();
    out.virtualDisplay = std::make_unique<NullVirtualDisplayPort>();
    out.topology = std::make_unique<NullDisplayTopologyPort>();
    return out;
}

} // namespace satellite::screen
