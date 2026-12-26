// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux keep-awake port (IKeepAwakePort) over runtime-loaded libdbus-1.so.3:
//   1. org.freedesktop.portal.Inhibit (session bus, SUSPEND | IDLE)
//   2. org.freedesktop.ScreenSaver.Inhibit (session bus)
//   3. org.freedesktop.login1.Manager.Inhibit (system bus, idle:sleep fd)
#pragma once

#include "core/screen/keep_awake_port.h"
#include "platform/linux/screen/dbus_runtime.h"

#include <cstdint>
#include <mutex>
#include <string>

namespace satellite::screen::linuxos {

class LinuxKeepAwakePort final : public IKeepAwakePort {
  public:
    LinuxKeepAwakePort() = default;
    ~LinuxKeepAwakePort() override { LinuxKeepAwakePort::hold(false); }
    LinuxKeepAwakePort(const LinuxKeepAwakePort&) = delete;
    LinuxKeepAwakePort& operator=(const LinuxKeepAwakePort&) = delete;

    void hold(bool awake) override;

  private:
    enum class ActiveKind : uint8_t { None, Portal, ScreenSaver, Login1 };

    bool tryPortalInhibit();
    bool tryScreenSaverInhibit();
    bool tryLogin1Inhibit();
    void releaseLocked() noexcept;

    std::mutex mtx_;
    ActiveKind active_ = ActiveKind::None;
    DbusPrivateConnection bus_;
    std::string portalRequestPath_;
    uint32_t screenSaverCookie_ = 0;
    int login1Fd_ = -1;
};

} // namespace satellite::screen::linuxos
