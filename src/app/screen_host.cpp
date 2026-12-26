// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/types.h"
#include "net/udp_media_socket.h"
#ifdef _WIN32
#include "platform/windows/screen/wasapi_sound.h"
#include "platform/windows/screen/win_apps_port.h"
#include "platform/windows/screen/win_keep_awake.h"
#include "platform/windows/screen/windows_picture_port.h"
#elif defined(__linux__)
#include "platform/linux/screen/linux_screen_host.h"
#endif

#include <cstdlib>
#include <string>
#include <utility>

namespace satellite::screen {

std::string screenSourceFromEnvironment() {
#ifdef _MSC_VER
    char* raw = nullptr;
    size_t size = 0;
    if (_dupenv_s(&raw, &size, "SATELLITE_SCREEN_SOURCE") != 0 || raw == nullptr) return {};
    std::string value(raw);
    std::free(raw);
    return value;
#else
    const char* const raw = std::getenv("SATELLITE_SCREEN_SOURCE");
    return raw == nullptr ? std::string() : std::string(raw);
#endif
}

bool usesSyntheticScreen(std::string_view version, std::string_view source) noexcept {
    return version.ends_with("-dev") && source == "synthetic";
}

bool usesPatternScreen(std::string_view version, std::string_view source) noexcept {
    return version.ends_with("-dev") && source == "pattern";
}

ScreenHostPorts ScreenHostPorts::forThisRun(std::unique_ptr<ICastPort> cast, ILogPort* log,
                                            ScreenHostCallbacks callbacks) {
    ScreenHostPorts out =
        make(usesSyntheticScreen(SATELLITE_VERSION, screenSourceFromEnvironment()), log,
             std::move(callbacks));
    if (cast) out.cast_ = std::move(cast);
    return out;
}

ScreenHostPorts ScreenHostPorts::make(bool synthetic, ILogPort* log,
                                      ScreenHostCallbacks callbacks) {
    ScreenHostPorts out;
    if (synthetic) {
        callbacks = {};
        out.picture_ = std::make_unique<SyntheticPicture>();
        out.sound_ = std::make_unique<SyntheticSound>();
        out.apps_ = std::make_unique<DesktopOnly>();
        out.cast_ = std::make_unique<NoCast>();
        out.keepAwake_ = std::make_unique<NoKeepAwake>();
    } else {
#ifdef _WIN32
        callbacks = {};
        out.picture_ = std::make_unique<win::WindowsPicturePort>();
        out.sound_ = std::make_unique<WasapiSoundPort>(log);
        out.apps_ = std::make_unique<WinAppsPort>();
        out.cast_ = std::make_unique<NoCast>();
        out.keepAwake_ = std::make_unique<WinKeepAwakePort>(log);
#elif defined(__linux__)
        linuxos::LinuxOwnedScreenPorts native = linuxos::makeLinuxScreenPorts(std::move(callbacks));
        out.picture_ = std::move(native.picture);
        out.sound_ = std::move(native.sound);
        out.apps_ = std::move(native.apps);
        out.cast_ = std::move(native.cast);
        out.keepAwake_ = std::move(native.keepAwake);
#else
        callbacks = {};
        out.picture_ = std::make_unique<NoPicture>();
        out.sound_ = std::make_unique<NoSound>();
        out.apps_ = std::make_unique<DesktopOnly>();
        out.cast_ = std::make_unique<NoCast>();
        out.keepAwake_ = std::make_unique<NoKeepAwake>();
#endif
    }
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    out.virtualDisplay_ = std::make_unique<NullVirtualDisplayPort>();
    out.topology_ = std::make_unique<NullDisplayTopologyPort>();
    return out;
}

ScreenHostPorts ScreenHostPorts::fromPorts(std::unique_ptr<IPicturePort> picture,
                                           std::unique_ptr<ISoundPort> sound,
                                           std::unique_ptr<IAppsPort> apps,
                                           std::unique_ptr<ICastPort> cast,
                                           std::unique_ptr<IKeepAwakePort> keepAwake, ILogPort* log,
                                           std::unique_ptr<IVirtualDisplayPort> virtualDisplay,
                                           std::unique_ptr<IDisplayTopologyPort> topology) {
    ScreenHostPorts out;
    out.picture_ = std::move(picture);
    out.sound_ = std::move(sound);
    out.apps_ = std::move(apps);
    out.cast_ = std::move(cast);
    out.keepAwake_ = std::move(keepAwake);
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    out.virtualDisplay_ =
        virtualDisplay ? std::move(virtualDisplay) : std::make_unique<NullVirtualDisplayPort>();
    out.topology_ = topology ? std::move(topology) : std::make_unique<NullDisplayTopologyPort>();
    return out;
}

ScreenPorts ScreenHostPorts::refs() const {
    return {*picture_,      *sound_, *apps_, *cast_, *keepAwake_, *socket_, virtualDisplay_.get(),
            topology_.get()};
}

} // namespace satellite::screen
