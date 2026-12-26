// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "platform/linux/screen/linux_apps.h"
#include "platform/linux/screen/linux_keep_awake.h"
#include "platform/linux/screen/linux_picture_port.h"
#include "platform/linux/screen/linux_sound.h"

namespace satellite::screen::linuxos {

LinuxOwnedScreenPorts makeLinuxScreenPorts(ScreenHostCallbacks callbacks) {
    LinuxOwnedScreenPorts out;
    out.picture = std::make_unique<LinuxPicturePort>(std::move(callbacks.loadRestoreToken),
                                                     std::move(callbacks.saveRestoreToken));
    out.sound = std::make_unique<LinuxSoundPort>();
    out.apps = std::make_unique<LinuxAppsPort>();
    out.cast = std::make_unique<NoCast>();
    out.keepAwake = std::make_unique<LinuxKeepAwakePort>();
    return out;
}

} // namespace satellite::screen::linuxos
