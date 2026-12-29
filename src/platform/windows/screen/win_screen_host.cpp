// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "platform/windows/screen/wasapi_sound.h"
#include "platform/windows/screen/win_apps_port.h"
#include "platform/windows/screen/win_display_capture_hub.h"
#include "platform/windows/screen/win_display_probe.h"
#include "platform/windows/screen/win_display_topology.h"
#include "platform/windows/screen/win_encode_pipeline.h"
#include "platform/windows/screen/win_keep_awake.h"
#include "platform/windows/screen/win_picture_support_adapter.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <memory>
#include <utility>

namespace satellite::screen::win {

NativeOwnedScreenPorts makeWindowsScreenPorts(ILogPort* log) {
    NativeOwnedScreenPorts out;
    auto vdisplay = std::make_shared<WinVirtualDisplayPool>();
    auto topology = std::make_shared<WindowsDisplayTopologyPort>(vdisplay);
    auto supportAdapter = std::make_unique<WinPictureSupportAdapter>(vdisplay, topology);
    auto* rawSupportAdapter = supportAdapter.get();
    out.picture = std::move(supportAdapter);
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
    out.encodePoolFactories.makeCaptureHub = [rawVdisplay, rawSupportAdapter]() {
        return std::make_unique<WinDisplayCaptureHub>(
            rawVdisplay,
            [rawSupportAdapter]() {
                if (rawSupportAdapter != nullptr) {
                    rawSupportAdapter->notifySupportChangedAsync();
                }
            });
    };
    out.encodePoolFactories.makeEncodePipeline = []() {
        return std::make_unique<WinEncodePipeline>();
    };
    out.encodePoolFactories.probeAdapters = []() { return probeWindowsEncodeAdapters(); };
    return out;
}

} // namespace satellite::screen::win

namespace satellite::screen {

NativeOwnedScreenPorts makeNativeScreenPorts(ILogPort* log, ScreenHostCallbacks /*callbacks*/) {
    return win::makeWindowsScreenPorts(log);
}

} // namespace satellite::screen
