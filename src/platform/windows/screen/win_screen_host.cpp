// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "platform/windows/screen/wasapi_sound.h"
#include "platform/windows/screen/win_apps_port.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_display_enum.h"
#include "platform/windows/screen/win_display_topology.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#include "platform/windows/screen/win_keep_awake.h"
#include "platform/windows/screen/win_virtual_display_pool.h"
#include "platform/windows/screen/windows_picture_port.h"

#include <memory>
#include <utility>
#include <vector>

namespace satellite::screen::win {

NativeOwnedScreenPorts makeWindowsScreenPorts(ILogPort* log) {
    NativeOwnedScreenPorts out;
    auto vdisplay = std::make_shared<WinVirtualDisplayPool>();
    auto topology = std::make_shared<WindowsDisplayTopologyPort>(vdisplay);
    out.picture = std::make_unique<WindowsPicturePort>(vdisplay, topology);
    out.sound = std::make_unique<WasapiSoundPort>(log);
    out.apps = std::make_unique<WinAppsPort>();
    out.cast = std::make_unique<NoCast>();
    out.keepAwake = std::make_unique<WinKeepAwakePort>(log);
    out.virtualDisplay =
        std::make_unique<SharedVirtualDisplayPort<WinVirtualDisplayPool>>(vdisplay);
    auto* rawVdisplay = vdisplay.get();
    out.virtualDisplayPool =
        std::make_unique<SharedVirtualDisplayPool<WinVirtualDisplayPool>>(std::move(vdisplay));
    out.topology = std::make_unique<SharedDisplayTopologyPort<WindowsDisplayTopologyPort>>(
        std::move(topology));
    out.encodePoolFactories.makeCaptureHub = [rawVdisplay]() {
        return std::make_unique<WinDisplayCaptureHub>(rawVdisplay);
    };
    out.encodePoolFactories.makeEncodePipeline = []() {
        return std::make_unique<WinEncodePipeline>();
    };
    out.encodePoolFactories.probeAdapters = []() {
        std::vector<EncodeAdapterCapacity> caps;
        const WinDisplaySnapshot snap = probePrimaryDisplay();
        uint32_t idx = 0U;
        for (const auto& ad : snap.allAdapters) {
            if (ad.isSoftwareAdapter) continue;
            EncodeAdapterCapacity c;
            c.adapterIndex = idx++;
            c.primary = ad.isDisplayOwner || (c.adapterIndex == 0U);
            c.hardwareEncodeAvailable = true;
            c.maxConcurrentSessions = 8U;
            caps.push_back(c);
        }
        if (caps.empty()) { caps.push_back(EncodeAdapterCapacity{0U, true, false, 8U, 0U, 0.0}); }
        return caps;
    };
    return out;
}

} // namespace satellite::screen::win

namespace satellite::screen {

NativeOwnedScreenPorts makeNativeScreenPorts(ILogPort* log, ScreenHostCallbacks /*callbacks*/) {
    return win::makeWindowsScreenPorts(log);
}

} // namespace satellite::screen
