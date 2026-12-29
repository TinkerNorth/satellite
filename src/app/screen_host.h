// SPDX-License-Identifier: LGPL-3.0-or-later

// What stands behind the screen on this PC: the platform's ports where there are
// any, or the synthetic ones a development build shows on request.
#pragma once

#include "app/screen_service.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace satellite::screen {

// SATELLITE_SCREEN_SOURCE=synthetic / pattern. A development build's version ends
// in "-dev"; a release, whatever its environment says, shows a real screen or none.
bool usesSyntheticScreen(std::string_view version, std::string_view source) noexcept;
bool usesPatternScreen(std::string_view version, std::string_view source) noexcept;
std::string screenSourceFromEnvironment();

// Optional persistence hooks used by platforms that cache an OS consent token
// (for example Linux xdg-desktop-portal ScreenCast restore_token).
struct ScreenHostCallbacks {
    std::function<std::string()> loadRestoreToken;
    std::function<void(const std::string&)> saveRestoreToken;
};

// Owns the ports and the socket, for as long as the screen service that uses them.
class ScreenHostPorts {
  public:
    // `cast` is null where there is none.
    static ScreenHostPorts forThisRun(std::unique_ptr<ICastPort> cast = nullptr,
                                      ILogPort* log = nullptr, ScreenHostCallbacks callbacks = {});
    static ScreenHostPorts make(bool synthetic, ILogPort* log = nullptr,
                                ScreenHostCallbacks callbacks = {});
    static ScreenHostPorts
    fromPorts(std::unique_ptr<IPicturePort> picture, std::unique_ptr<ISoundPort> sound,
              std::unique_ptr<IAppsPort> apps, std::unique_ptr<ICastPort> cast,
              std::unique_ptr<IKeepAwakePort> keepAwake, ILogPort* log = nullptr,
              std::unique_ptr<IVirtualDisplayPort> virtualDisplay = nullptr,
              std::unique_ptr<IDisplayTopologyPort> topology = nullptr,
              std::unique_ptr<IVirtualDisplayPool> virtualDisplayPool = nullptr,
              EncodePoolFactories encodePoolFactories = {});

    ScreenPorts refs() const;

  private:
    std::unique_ptr<IPicturePort> picture_;
    std::unique_ptr<ISoundPort> sound_;
    std::unique_ptr<IAppsPort> apps_;
    std::unique_ptr<ICastPort> cast_;
    std::unique_ptr<IKeepAwakePort> keepAwake_;
    std::unique_ptr<IMediaSocket> socket_;
    std::unique_ptr<IVirtualDisplayPort> virtualDisplay_;
    std::unique_ptr<IDisplayTopologyPort> topology_;
    std::unique_ptr<IVirtualDisplayPool> virtualDisplayPool_;
    EncodePoolFactories encodePoolFactories_{};
};

} // namespace satellite::screen
