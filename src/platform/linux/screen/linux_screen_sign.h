// SPDX-License-Identifier: LGPL-3.0-or-later

// Persistent tray-less Linux sign and live D-Bus sharing indicator (Amended D-93):
//   - Detects whether an active StatusNotifierItem host renders a system tray.
//   - When no SNI tray host is active (GNOME Shell, minimal Wayland compositors,
//     or headless builds), posts a persistent resident desktop notification
//     (resident=true, expire_timeout=0) naming the watching/listening device with
//     a live `Stop` action and body-click opening the Dashboard, closing it as
//     soon as viewing/listening ends.
//   - When an SNI tray host is active, posts the one-shot start notification when
//     a device begins viewing the screen or playing sound alone.
//   - Always updates org.freedesktop.portal.Background SetStatus so GNOME Shell's
//     Background Apps Quick Settings panel keeps the live sign even if a
//     notification is dismissed.
// Uses runtime-loaded libdbus-1.so.3 (zero GTK/libnotify/libdbus link deps).
#pragma once

#include "core/screen/screen_api.h"
#include "core/sys/timed_wake.h"
#include "platform/linux/screen/dbus_runtime.h"

#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::linuxos {

struct ActiveScreenSign {
    std::string screenDevice;
    std::string soundDevice;
    bool operator==(const ActiveScreenSign&) const = default;
};

// Extracts active screen and distinct-sound device names from ScreenOverview.
ActiveScreenSign activeSignFromOverview(const ScreenOverview& overview);

class LinuxScreenSign {
  public:
    using StopFn = std::function<void()>;
    using WebPortFn = std::function<int()>;

    LinuxScreenSign(StopFn onStop, WebPortFn webPort, std::string iconPath);
    ~LinuxScreenSign() { stop(); }
    LinuxScreenSign(const LinuxScreenSign&) = delete;
    LinuxScreenSign& operator=(const LinuxScreenSign&) = delete;

    void start();
    void stop();

    // Non-blocking: records desired state and wakes the background D-Bus worker.
    void sync(const ActiveScreenSign& sign);
    // When the SNI tray already posts localized one-shot start notices via libnotify,
    // suppress duplicate D-Bus one-shot notices while keeping resident tray-less notices
    // and Background portal status active.
    void setTrayNotifies(bool enabled) noexcept {
        trayNotifies_.store(enabled, std::memory_order_release);
    }

  private:
    void run();
    bool hasActiveSniTrayHost(const DbusPrivateConnection& bus) const;
    void setBackgroundPortalStatus(const DbusPrivateConnection& bus, const std::string& message);
    uint32_t postNotification(const DbusPrivateConnection& bus, uint32_t replacesId,
                              const std::string& summary, const std::string& body, bool resident);
    void closeNotification(const DbusPrivateConnection& bus, uint32_t id);
    void openDashboard() const;
    bool reapSpawned() const;

    StopFn onStop_;
    WebPortFn webPort_;
    std::string iconPath_;

    std::mutex mtx_;
    ActiveScreenSign wanted_;
    bool dirty_ = false;

    mutable std::mutex spawnedMtx_;
    mutable std::vector<pid_t> spawnedPids_;

    satellite::TimedWake wake_;
    std::atomic<bool> trayNotifies_{false};
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};

} // namespace satellite::screen::linuxos
