// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/linux_screen_sign.h"

#include "core/tracked_mutex.h"
#include "core/tray_status.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <vector>

extern char** environ;

namespace satellite::screen::linuxos {

namespace {

constexpr const char* NOTIFY_DEST = "org.freedesktop.Notifications";
constexpr const char* NOTIFY_PATH = "/org/freedesktop/Notifications";
constexpr const char* NOTIFY_IFACE = "org.freedesktop.Notifications";

constexpr const char* BG_PORTAL_DEST = "org.freedesktop.portal.Desktop";
constexpr const char* BG_PORTAL_PATH = "/org/freedesktop/portal/desktop";
constexpr const char* BG_PORTAL_IFACE = "org.freedesktop.portal.Background";

constexpr const char* SNI_WATCHER_DEST = "org.kde.StatusNotifierWatcher";
constexpr const char* SNI_WATCHER_PATH = "/StatusNotifierWatcher";
constexpr const char* SNI_WATCHER_IFACE = "org.kde.StatusNotifierWatcher";

std::string fallbackDeviceName(const std::string& name) {
    return name.empty() ? std::string("a paired device") : name;
}

} // namespace

ActiveScreenSign activeSignFromOverview(const ScreenOverview& overview) {
    ActiveScreenSign out;
    if (overview.cast) { out.screenDevice = fallbackDeviceName(overview.cast->name); }
    for (const ScreenOverview::Viewer& v : overview.viewers) {
        if (v.params.video && out.screenDevice.empty()) {
            out.screenDevice = fallbackDeviceName(v.name);
        }
    }
    for (const ScreenOverview::Viewer& v : overview.viewers) {
        if (v.params.audioChannels != 0) {
            const std::string audioName = fallbackDeviceName(v.name);
            if (out.screenDevice.empty() || audioName != out.screenDevice) {
                out.soundDevice = audioName;
                break;
            }
        }
    }
    return out;
}

LinuxScreenSign::LinuxScreenSign(StopFn onStop, WebPortFn webPort, std::string iconPath)
    : onStop_(std::move(onStop)), webPort_(std::move(webPort)), iconPath_(std::move(iconPath)) {}

void LinuxScreenSign::start() {
    if (worker_.joinable()) return;
    stopping_.store(false, std::memory_order_release);
    worker_ = std::thread([this] {
        const ScopedThreadRole role(ThreadRole::Background);
        run();
    });
}

void LinuxScreenSign::stop() {
    if (!worker_.joinable()) {
        reapSpawned();
        return;
    }
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    worker_.join();
    reapSpawned();
}

void LinuxScreenSign::sync(const ActiveScreenSign& sign) {
    bool wakeNeeded = false;
    {
        const std::lock_guard<std::mutex> lock(mtx_);
        if (sign != wanted_) {
            wanted_ = sign;
            dirty_ = true;
            wakeNeeded = true;
        }
    }
    if (wakeNeeded) wake_.notify();
}

bool LinuxScreenSign::hasActiveSniTrayHost(const DbusPrivateConnection& bus) const {
    if (!bus.connected() || !bus.nameHasOwner(SNI_WATCHER_DEST)) return false;
    const std::optional<bool> registered = bus.getBoolProperty(
        SNI_WATCHER_DEST, SNI_WATCHER_PATH, SNI_WATCHER_IFACE, "IsStatusNotifierHostRegistered");
    return registered.value_or(false);
}

void LinuxScreenSign::setBackgroundPortalStatus(const DbusPrivateConnection& bus,
                                                const std::string& message) {
    if (!bus.connected()) return;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(
        &api, api.msgNewMethodCall(BG_PORTAL_DEST, BG_PORTAL_PATH, BG_PORTAL_IFACE, "SetStatus"));
    if (!req) return;
    DBusIterBuf iter{};
    DBusIterBuf dict{};
    api.msgIterInitAppend(req.get(), &iter);
    api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &dict);
    dbusAppendDictString(api, dict, "message", message.c_str());
    api.msgIterCloseContainer(&iter, &dict);
    const DbusMessageHandle ignored = bus.call(req.get(), 1500);
    if (!ignored) return;
}

uint32_t LinuxScreenSign::postNotification(const DbusPrivateConnection& bus, uint32_t replacesId,
                                           const std::string& summary, const std::string& body,
                                           bool resident) {
    if (!bus.connected()) return 0;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(
        &api, api.msgNewMethodCall(NOTIFY_DEST, NOTIFY_PATH, NOTIFY_IFACE, "Notify"));
    if (!req) return 0;

    DBusIterBuf iter{};
    api.msgIterInitAppend(req.get(), &iter);
    const char* const icon = iconPath_.empty() ? "dish-satellite-symbolic" : iconPath_.c_str();
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, "Satellite");
    api.msgIterAppendBasic(&iter, DBUS_TYPE_UINT32_CODE, &replacesId);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, icon);
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, summary.c_str());
    dbusAppendString(api, iter, DBUS_TYPE_STRING_CODE, body.c_str());

    DBusIterBuf actions{};
    api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "s", &actions);
    dbusAppendString(api, actions, DBUS_TYPE_STRING_CODE, "default");
    dbusAppendString(api, actions, DBUS_TYPE_STRING_CODE, "Open Dashboard");
    if (resident) {
        dbusAppendString(api, actions, DBUS_TYPE_STRING_CODE, "stop");
        dbusAppendString(api, actions, DBUS_TYPE_STRING_CODE, "Stop");
    }
    api.msgIterCloseContainer(&iter, &actions);

    DBusIterBuf hints{};
    api.msgIterOpenContainer(&iter, DBUS_TYPE_ARRAY_CODE, "{sv}", &hints);
    if (resident) dbusAppendDictBool(api, hints, "resident", true);
    dbusAppendDictByte(api, hints, "urgency", 1U);
    dbusAppendDictString(api, hints, "category", "device");
    api.msgIterCloseContainer(&iter, &hints);

    const int32_t timeoutMs = resident ? 0 : -1;
    api.msgIterAppendBasic(&iter, DBUS_TYPE_INT32_CODE, &timeoutMs);

    const DbusMessageHandle reply = bus.call(req.get(), 2000);
    if (!reply) return 0;
    DBusIterBuf riter{};
    if (api.msgIterInit(reply.get(), &riter) == 0U ||
        api.msgIterGetArgType(&riter) != DBUS_TYPE_UINT32_CODE) {
        return 0;
    }
    uint32_t id = 0;
    api.msgIterGetBasic(&riter, &id);
    return id;
}

void LinuxScreenSign::closeNotification(const DbusPrivateConnection& bus, uint32_t id) {
    if (!bus.connected() || id == 0U) return;
    const DbusApi& api = bus.api();
    const DbusMessageHandle req(
        &api, api.msgNewMethodCall(NOTIFY_DEST, NOTIFY_PATH, NOTIFY_IFACE, "CloseNotification"));
    if (!req) return;
    DBusIterBuf iter{};
    api.msgIterInitAppend(req.get(), &iter);
    api.msgIterAppendBasic(&iter, DBUS_TYPE_UINT32_CODE, &id);
    const DbusMessageHandle ignored = bus.call(req.get(), 1000);
    if (!ignored) return;
}

void LinuxScreenSign::openDashboard() const {
    reapSpawned();
    const int port = webPort_ ? webPort_() : DEFAULT_WEB_PORT;
    std::string prog = "xdg-open";
    std::string url = "http://localhost:" + std::to_string(port) + "/dashboard";
    char* argv[] = {prog.data(), url.data(), nullptr};

    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, prog.c_str(), &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return;
    if (pid > 0) {
        const std::lock_guard<std::mutex> lock(spawnedMtx_);
        spawnedPids_.push_back(pid);
    }
    reapSpawned();
}

bool LinuxScreenSign::reapSpawned() const {
    const std::lock_guard<std::mutex> lock(spawnedMtx_);
    auto it = spawnedPids_.begin();
    while (it != spawnedPids_.end()) {
        int status = 0;
        const pid_t r = ::waitpid(*it, &status, WNOHANG);
        if (r > 0 || (r < 0 && errno == ECHILD)) {
            it = spawnedPids_.erase(it);
        } else {
            ++it;
        }
    }
    return !spawnedPids_.empty();
}

void LinuxScreenSign::run() {
    DbusPrivateConnection bus;
    bool matchesAdded = false;
    ActiveScreenSign applied;
    uint32_t residentId = 0;
    std::string lastBgStatus;

    const auto ensureBus = [&]() -> bool {
        if (bus.connected()) return true;
        if (!bus.connect(DBUS_BUS_SESSION_TYPE)) return false;
        if (!matchesAdded) {
            bus.addMatch(
                "type='signal',interface='org.freedesktop.Notifications',member='ActionInvoked'");
            bus.addMatch("type='signal',interface='org.freedesktop.Notifications',member='"
                         "NotificationClosed'");
            matchesAdded = true;
        }
        return true;
    };

    while (!stopping_.load(std::memory_order_acquire)) {
        ActiveScreenSign next;
        bool hasChange = false;
        {
            const std::lock_guard<std::mutex> lock(mtx_);
            if (dirty_) {
                next = wanted_;
                dirty_ = false;
                hasChange = true;
            }
        }

        if (hasChange && ensureBus()) {
            satellite::tray::TrayStatusInput in;
            in.screenDevice = next.screenDevice;
            in.soundDevice = next.soundDevice;

            const std::string bgStatus = satellite::tray::formatBackgroundPortalStatus(in);
            if (bgStatus != lastBgStatus) {
                setBackgroundPortalStatus(bus, bgStatus);
                lastBgStatus = bgStatus;
            }

            const bool active = !next.screenDevice.empty() || !next.soundDevice.empty();
            const bool trayPresent = hasActiveSniTrayHost(bus);
            if (!active) {
                if (residentId != 0U) {
                    closeNotification(bus, residentId);
                    residentId = 0;
                }
            } else if (!trayPresent) {
                // Persistent resident notification with live Stop action on tray-less desktops.
                const std::string summary = satellite::tray::formatResidentSignSummary(in);
                const std::string body = satellite::tray::formatResidentSignBody(in);
                residentId = postNotification(bus, residentId, summary, body, /*resident=*/true);
            } else {
                // Tray host present: close any prior resident notice and post a
                // one-shot start notification when a device starts screen or standalone sound.
                if (residentId != 0U) {
                    closeNotification(bus, residentId);
                    residentId = 0;
                }
                const bool screenStarted =
                    !next.screenDevice.empty() && next.screenDevice != applied.screenDevice;
                const bool soloSoundStarted = next.screenDevice.empty() &&
                                              !next.soundDevice.empty() &&
                                              next.soundDevice != applied.soundDevice;
                if ((screenStarted || soloSoundStarted) &&
                    !trayNotifies_.load(std::memory_order_acquire)) {
                    const std::string summary = satellite::tray::formatResidentSignSummary(in);
                    const std::string body = satellite::tray::formatResidentSignBody(in);
                    postNotification(bus, 0U, summary, body, /*resident=*/false);
                }
            }
            applied = next;
        }

        // Only poll D-Bus signals while a resident notification with a Stop button is live.
        if (residentId != 0U && bus.connected()) {
            const DbusApi& api = bus.api();
            if (api.connReadWrite(bus.raw(), 200) != 0U) {
                while (DBusMessage* const raw = api.connPopMessage(bus.raw())) {
                    const DbusMessageHandle msg(&api, raw);
                    if (api.msgIsSignal(msg.get(), NOTIFY_IFACE, "ActionInvoked") != 0U) {
                        DBusIterBuf iter{};
                        if (api.msgIterInit(msg.get(), &iter) != 0U &&
                            api.msgIterGetArgType(&iter) == DBUS_TYPE_UINT32_CODE) {
                            uint32_t id = 0;
                            api.msgIterGetBasic(&iter, &id);
                            if (id == residentId && api.msgIterNext(&iter) != 0U &&
                                api.msgIterGetArgType(&iter) == DBUS_TYPE_STRING_CODE) {
                                const char* const action = dbusReadString(api, iter);
                                if (action != nullptr && std::strcmp(action, "stop") == 0) {
                                    if (onStop_) onStop_();
                                } else if (action != nullptr &&
                                           std::strcmp(action, "default") == 0) {
                                    openDashboard();
                                }
                            }
                        }
                    } else if (api.msgIsSignal(msg.get(), NOTIFY_IFACE, "NotificationClosed") !=
                               0U) {
                        DBusIterBuf iter{};
                        if (api.msgIterInit(msg.get(), &iter) != 0U &&
                            api.msgIterGetArgType(&iter) == DBUS_TYPE_UINT32_CODE) {
                            uint32_t id = 0;
                            api.msgIterGetBasic(&iter, &id);
                            if (id == residentId) residentId = 0;
                        }
                    }
                }
            }
            continue;
        }

        const bool hasChildren = reapSpawned();
        // 0 Hz idle when no resident notification or un-reaped xdg-open child is active.
        if (hasChildren) {
            wake_.wait(std::chrono::steady_clock::now() + std::chrono::seconds(1));
        } else {
            wake_.wait(std::nullopt);
        }
    }

    // Clear persistent sign cleanly on shutdown.
    if (bus.connected()) {
        if (residentId != 0U) closeNotification(bus, residentId);
        if (!lastBgStatus.empty()) setBackgroundPortalStatus(bus, "");
        bus.close();
    }
}

} // namespace satellite::screen::linuxos
