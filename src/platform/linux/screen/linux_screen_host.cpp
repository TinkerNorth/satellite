// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "platform/linux/screen/linux_apps.h"
#include "platform/linux/screen/linux_display_capture_hub.h"
#include "platform/linux/screen/linux_display_topology.h"
#include "platform/linux/screen/linux_encode_pipeline.h"
#include "platform/linux/screen/linux_keep_awake.h"
#include "platform/linux/screen/linux_picture_port.h"
#include "platform/linux/screen/linux_sound.h"
#include "platform/linux/screen/linux_vdisplay.h"
#include "platform/linux/screen/linux_virtual_display_pool.h"

#include <memory>
#include <utility>

namespace satellite::screen::linuxos {

NativeOwnedScreenPorts makeLinuxScreenPorts(ScreenHostCallbacks callbacks) {
    NativeOwnedScreenPorts out;
    auto vdisplay = std::make_shared<LinuxVirtualDisplayPort>();
    auto topology = std::make_shared<LinuxDisplayTopologyPort>(vdisplay);
    out.picture = std::make_unique<LinuxPicturePort>(std::move(callbacks.loadRestoreToken),
                                                     std::move(callbacks.saveRestoreToken),
                                                     vdisplay, topology);
    out.sound = std::make_unique<LinuxSoundPort>();
    out.apps = std::make_unique<LinuxAppsPort>();
    out.cast = std::make_unique<NoCast>();
    out.keepAwake = std::make_unique<LinuxKeepAwakePort>();
    out.virtualDisplay =
        std::make_unique<SharedVirtualDisplayPort<LinuxVirtualDisplayPort>>(std::move(vdisplay));
    out.topology =
        std::make_unique<SharedDisplayTopologyPort<LinuxDisplayTopologyPort>>(std::move(topology));
    out.virtualDisplayPool = std::make_unique<LinuxVirtualDisplayPool>();
    // Keep encodePoolFactories unset on Linux until LinuxDisplayCaptureHub drives live
    // PipeWire/X11 capture producers so single- and multi-session playback uses LinuxPicturePort.
    return out;
}

} // namespace satellite::screen::linuxos

namespace satellite::screen {

NativeOwnedScreenPorts makeNativeScreenPorts(ILogPort* /*log*/,
                                             const ScreenHostCallbacks& callbacks) {
    return linuxos::makeLinuxScreenPorts(callbacks);
}

} // namespace satellite::screen
