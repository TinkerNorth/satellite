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

ScreenHostPorts ScreenHostPorts::forThisRun(ILogPort* log) {
    return make(usesSyntheticScreen(SATELLITE_VERSION, screenSourceFromEnvironment()), log);
}

ScreenHostPorts ScreenHostPorts::make(bool synthetic, ILogPort* log) {
    ScreenHostPorts out;
    if (synthetic) {
        out.picture_ = std::make_unique<SyntheticPicture>();
        out.sound_ = std::make_unique<SyntheticSound>();
    } else {
        out.picture_ = std::make_unique<NoPicture>();
#ifdef _WIN32
        out.sound_ = std::make_unique<WasapiSoundPort>(log);
#else
        out.sound_ = std::make_unique<NoSound>();
#endif
    }
#ifdef _WIN32
    out.apps_ = std::make_unique<WinAppsPort>();
    out.keepAwake_ = std::make_unique<WinKeepAwakePort>(log);
#else
    out.apps_ = std::make_unique<DesktopOnly>();
    out.keepAwake_ = std::make_unique<NoKeepAwake>();
#endif
    out.cast_ = std::make_unique<NoCast>();
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    return out;
}

ScreenHostPorts ScreenHostPorts::fromPorts(std::unique_ptr<IPicturePort> picture,
                                           std::unique_ptr<ISoundPort> sound,
                                           std::unique_ptr<IAppsPort> apps,
                                           std::unique_ptr<ICastPort> cast,
                                           std::unique_ptr<IKeepAwakePort> keepAwake,
                                           ILogPort* log) {
    ScreenHostPorts out;
    out.picture_ = std::move(picture);
    out.sound_ = std::move(sound);
    out.apps_ = std::move(apps);
    out.cast_ = std::move(cast);
    out.keepAwake_ = std::move(keepAwake);
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    return out;
}

ScreenPorts ScreenHostPorts::refs() const {
    return {*picture_, *sound_, *apps_, *cast_, *keepAwake_, *socket_};
}

} // namespace satellite::screen
