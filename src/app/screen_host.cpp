// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/screen_host.h"

#include "adapters/screen/desktop_only.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/types.h"
#include "native_screen_host.h" // mirrored platform seam (zero platform/<os>/ path!)
#include "net/udp_media_socket.h"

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
        out.virtualDisplay_ = std::make_unique<NullVirtualDisplayPort>();
        out.topology_ = std::make_unique<NullDisplayTopologyPort>();
    } else {
        NativeOwnedScreenPorts native = makeNativeScreenPorts(log, std::move(callbacks));
        out.picture_ = std::move(native.picture);
        out.sound_ = std::move(native.sound);
        out.apps_ = std::move(native.apps);
        out.cast_ = std::move(native.cast);
        out.keepAwake_ = std::move(native.keepAwake);
        out.virtualDisplay_ = native.virtualDisplay ? std::move(native.virtualDisplay)
                                                    : std::make_unique<NullVirtualDisplayPort>();
        out.topology_ = native.topology ? std::move(native.topology)
                                        : std::make_unique<NullDisplayTopologyPort>();
        out.virtualDisplayPool_ = std::move(native.virtualDisplayPool);
        out.encodePoolFactories_ = std::move(native.encodePoolFactories);
    }
    out.socket_ = std::make_unique<UdpMediaSocket>(log);
    return out;
}

ScreenHostPorts ScreenHostPorts::fromPorts(std::unique_ptr<IPicturePort> picture,
                                           std::unique_ptr<ISoundPort> sound,
                                           std::unique_ptr<IAppsPort> apps,
                                           std::unique_ptr<ICastPort> cast,
                                           std::unique_ptr<IKeepAwakePort> keepAwake, ILogPort* log,
                                           std::unique_ptr<IVirtualDisplayPort> virtualDisplay,
                                           std::unique_ptr<IDisplayTopologyPort> topology,
                                           std::unique_ptr<IVirtualDisplayPool> virtualDisplayPool,
                                           EncodePoolFactories encodePoolFactories) {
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
    out.virtualDisplayPool_ = std::move(virtualDisplayPool);
    out.encodePoolFactories_ = std::move(encodePoolFactories);
    return out;
}

ScreenPorts ScreenHostPorts::refs() const {
    return {*picture_,
            *sound_,
            *apps_,
            *cast_,
            *keepAwake_,
            *socket_,
            virtualDisplay_.get(),
            topology_.get(),
            virtualDisplayPool_.get(),
            encodePoolFactories_};
}

} // namespace satellite::screen
