// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/types.h"
#include "platform/macos/screen/mac_apps_port.h"
#include "platform/macos/screen/mac_keep_awake_port.h"
#include "platform/macos/screen/mac_picture_port.h"
#include "platform/macos/screen/mac_sound_port.h"

#include <memory>
#include <string>

namespace satellite::screen {

ScreenHostPorts makeMacScreenHostPorts(std::unique_ptr<ICastPort> cast, ILogPort* log) {
    const std::string source = screenSourceFromEnvironment();
    if (usesSyntheticScreen(SATELLITE_VERSION, source)) {
        return ScreenHostPorts::forThisRun(std::move(cast), log);
    }

    std::unique_ptr<ICastPort> castPort = cast ? std::move(cast) : std::make_unique<NoCast>();
    if (usesPatternScreen(SATELLITE_VERSION, source)) {
        // Pattern mode runs the real VideoToolbox encoder without requiring
        // Screen & System Audio Recording permission; pair it with SyntheticSound
        // so automated runs never trigger a system TCC audio prompt.
        return ScreenHostPorts::fromPorts(
            std::make_unique<MacPicturePort>(MacPictureSource::Pattern),
            std::make_unique<SyntheticSound>(), std::make_unique<MacAppsPort>(),
            std::move(castPort), std::make_unique<MacKeepAwakePort>(), log);
    }

    return ScreenHostPorts::fromPorts(std::make_unique<MacPicturePort>(MacPictureSource::Display),
                                      std::make_unique<MacSoundPort>(),
                                      std::make_unique<MacAppsPort>(), std::move(castPort),
                                      std::make_unique<MacKeepAwakePort>(), log);
}

} // namespace satellite::screen
