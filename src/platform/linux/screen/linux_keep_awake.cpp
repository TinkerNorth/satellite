// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_keep_awake.h"

#include <unistd.h>

namespace satellite::screen::linuxos {

namespace {

constexpr const char* INHIBIT_APP_NAME = "Satellite";
constexpr const char* INHIBIT_REASON = "Showing this PC's screen";
constexpr uint32_t PORTAL_INHIBIT_SUSPEND = 4U;
constexpr uint32_t PORTAL_INHIBIT_IDLE = 8U;

} // namespace

bool LinuxKeepAwakePort::tryPortalInhibit() {
    DbusPrivateConnection bus;
    if (!bus.connect(DBUS_BUS_SESSION_TYPE)) return false;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(&api,
                                api.msgNewMethodCall("org.freedesktop.portal.Desktop",
                                                     "/org/freedesktop/portal/desktop",
                                                     "org.freedesktop.portal.Inhibit", "Inhibit"));
    if (!req) return false;

    DBusIterBuf iter{};
    DBusIterBuf dict{};
    api.msgIterInitAppend(req.get(), &iter);
    const uint32_t flags = PORTAL_INHIBIT_SUSPEND | PORTAL_INHIBIT_IDLE;
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, "");
    api.msgIterAppendBasic(&iter, DBUS_TYPE_UINT32_CODE, &flags);
    api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict);
    dbusAppendDictString(api, dict, "reason", INHIBIT_REASON);
    api.msgIterCloseContainer(&iter, &dict);

    const DbusMessageHandle reply = bus.call(req.get(), 3000);
    if (!reply) return false;
    DBusIterBuf riter{};
    if (api.msgIterInit(reply.get(), &riter) == 0U ||
        api.msgIterGetArgType(&riter) != DBUS_TYPE_OBJECT_PATH_CODE) {
        return false;
    }
    const char* const path = dbusReadString(api, riter);
    if (path == nullptr || path[0] == '\0') return false;

    bus_ = std::move(bus);
    portalRequestPath_ = path;
    active_ = ActiveKind::Portal;
    return true;
}

bool LinuxKeepAwakePort::tryScreenSaverInhibit() {
    DbusPrivateConnection bus;
    if (!bus.connect(DBUS_BUS_SESSION_TYPE)) return false;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(
        &api, api.msgNewMethodCall("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                   "org.freedesktop.ScreenSaver", "Inhibit"));
    if (!req) return false;

    DBusIterBuf iter{};
    api.msgIterInitAppend(req.get(), &iter);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, INHIBIT_APP_NAME);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, INHIBIT_REASON);

    const DbusMessageHandle reply = bus.call(req.get(), 3000);
    if (!reply) return false;
    DBusIterBuf riter{};
    if (api.msgIterInit(reply.get(), &riter) == 0U ||
        api.msgIterGetArgType(&riter) != DBUS_TYPE_UINT32_CODE) {
        return false;
    }
    uint32_t cookie = 0;
    api.msgIterGetBasic(&riter, &cookie);
    if (cookie == 0U) return false;

    bus_ = std::move(bus);
    screenSaverCookie_ = cookie;
    active_ = ActiveKind::ScreenSaver;
    return true;
}

bool LinuxKeepAwakePort::tryLogin1Inhibit() {
    DbusPrivateConnection bus;
    if (!bus.connect(DBUS_BUS_SYSTEM_TYPE)) return false;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(
        &api, api.msgNewMethodCall("org.freedesktop.login1", "/org/freedesktop/login1",
                                   "org.freedesktop.login1.Manager", "Inhibit"));
    if (!req) return false;

    DBusIterBuf iter{};
    api.msgIterInitAppend(req.get(), &iter);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, "idle:sleep");
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, INHIBIT_APP_NAME);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, INHIBIT_REASON);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, "block");

    const DbusMessageHandle reply = bus.call(req.get(), 3000);
    if (!reply) return false;
    DBusIterBuf riter{};
    if (api.msgIterInit(reply.get(), &riter) == 0U ||
        api.msgIterGetArgType(&riter) != DBUS_TYPE_UNIX_FD_CODE) {
        return false;
    }
    int fd = -1;
    api.msgIterGetBasic(&riter, &fd);
    if (fd < 0) return false;

    login1Fd_ = fd;
    active_ = ActiveKind::Login1;
    return true;
}

void LinuxKeepAwakePort::releaseLocked() noexcept {
    switch (active_) {
    case ActiveKind::None:
        break;
    case ActiveKind::Portal:
        if (bus_.connected() && !portalRequestPath_.empty()) {
            const DbusApi& api = bus_.api();
            const DbusMessageHandle req(&api, api.msgNewMethodCall("org.freedesktop.portal.Desktop",
                                                                   portalRequestPath_.c_str(),
                                                                   "org.freedesktop.portal.Request",
                                                                   "Close"));
            if (req) {
                const DbusMessageHandle ignored = bus_.call(req.get(), 1000);
                if (!ignored) break;
            }
        }
        portalRequestPath_.clear();
        bus_.close();
        break;
    case ActiveKind::ScreenSaver:
        if (bus_.connected() && screenSaverCookie_ != 0U) {
            const DbusApi& api = bus_.api();
            const DbusMessageHandle req(&api, api.msgNewMethodCall("org.freedesktop.ScreenSaver",
                                                                   "/org/freedesktop/ScreenSaver",
                                                                   "org.freedesktop.ScreenSaver",
                                                                   "UnInhibit"));
            if (req) {
                DBusIterBuf iter{};
                api.msgIterInitAppend(req.get(), &iter);
                api.msgIterAppendBasic(&iter, DBUS_TYPE_UINT32_CODE, &screenSaverCookie_);
                const DbusMessageHandle ignored = bus_.call(req.get(), 1000);
                if (!ignored) break;
            }
        }
        screenSaverCookie_ = 0U;
        bus_.close();
        break;
    case ActiveKind::Login1:
        if (login1Fd_ >= 0) {
            ::close(login1Fd_);
            login1Fd_ = -1;
        }
        break;
    }
    active_ = ActiveKind::None;
}

void LinuxKeepAwakePort::hold(bool awake) {
    const std::lock_guard<std::mutex> lock(mtx_);
    if (!awake) {
        releaseLocked();
        return;
    }
    if (active_ != ActiveKind::None) return;
    if (tryPortalInhibit()) return;
    if (tryScreenSaverInhibit()) return;
    tryLogin1Inhibit();
}

} // namespace satellite::screen::linuxos
