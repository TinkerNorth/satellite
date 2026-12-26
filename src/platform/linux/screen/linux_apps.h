// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux app launcher and /proc watcher (IAppsPort): Desktop + Steam Big Picture
// across native Steam, Flatpak, Snap, and SteamOS/Gamescope. Scrubs AppImage
// LD_LIBRARY_PATH / APPDIR before spawning and closes gently via
// steam://close/bigpicture or SIGTERM (never SIGKILL).
#pragma once

#include "core/screen/apps_port.h"
#include "core/screen/linux_apps_policy.h"
#include "net/timed_wake.h"

#include <sys/types.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace satellite::screen::linuxos {

class LinuxAppsPort final : public IAppsPort {
  public:
    LinuxAppsPort();
    ~LinuxAppsPort() override;
    LinuxAppsPort(const LinuxAppsPort&) = delete;
    LinuxAppsPort& operator=(const LinuxAppsPort&) = delete;

    std::vector<FoundApp> list() override;
    std::optional<int64_t> start(const std::string& id) override;
    void bringForward(const std::string& id) override;
    void askToClose(const std::string& id) override;
    void setChangeCallback(std::function<void()> changed) override;

  private:
    LinuxSteamPlan discoverSteam() const;
    std::vector<LinuxProcEntry> scanProc() const;
    std::optional<int64_t> spawnCommand(const LinuxCommand& cmd) const;
    bool reapSpawned() const;
    void watchLoop();

    std::mutex cbMtx_;
    std::function<void()> changed_;

    mutable std::mutex spawnedMtx_;
    mutable std::vector<pid_t> spawnedPids_;

    satellite::TimedWake wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> watchActive_{false};
    std::atomic<bool> lastRunning_{false};
    std::thread watcher_;
};

} // namespace satellite::screen::linuxos
