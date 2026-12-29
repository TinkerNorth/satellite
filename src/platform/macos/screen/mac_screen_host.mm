// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/screen/shared_screen_ports.h"
#include "core/types.h"
#include "platform/macos/screen/mac_apps_port.h"
#include "platform/macos/screen/mac_display_capture_hub.h"
#include "platform/macos/screen/mac_display_topology.h"
#include "platform/macos/screen/mac_encode_pipeline.h"
#include "platform/macos/screen/mac_keep_awake_port.h"
#include "platform/macos/screen/mac_picture_port.h"
#include "platform/macos/screen/mac_sound_port.h"
#include "platform/macos/screen/mac_vdisplay.h"
#include "platform/macos/screen/mac_virtual_display_pool.h"

#include <memory>
#include <string>
#include <utility>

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

    auto vdisplay = std::make_shared<MacVirtualDisplayPort>();
    auto topology = std::make_shared<MacDisplayTopologyPort>(vdisplay);
    // Keep encodePoolFactories unset on macOS until MacDisplayCaptureHub drives live
    // ScreenCaptureKit capture producers so live playback continues on MacPicturePort.
    return ScreenHostPorts::fromPorts(
        std::make_unique<MacPicturePort>(MacPictureSource::Display,
                                         MacEncoderMode::HardwarePreferred, vdisplay, topology),
        std::make_unique<MacSoundPort>(), std::make_unique<MacAppsPort>(), std::move(castPort),
        std::make_unique<MacKeepAwakePort>(), log,
        std::make_unique<SharedVirtualDisplayPort<MacVirtualDisplayPort>>(std::move(vdisplay)),
        std::make_unique<SharedDisplayTopologyPort<MacDisplayTopologyPort>>(std::move(topology)),
        std::make_unique<MacVirtualDisplayPool>());
}

} // namespace satellite::screen
