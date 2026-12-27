// SPDX-License-Identifier: LGPL-3.0-or-later

// Linux app launcher and /proc + X11 window watcher (IAppsPort): Desktop + Steam
// Big Picture across native Steam, Flatpak, Snap, and SteamOS/Gamescope. Scrubs
// AppImage LD_LIBRARY_PATH / APPDIR before spawning, closes gracefully via
// steam://close/bigpicture + verified SIGTERM, and supports explicit force close
// (flatpak kill / verified SIGKILL guarded by PID, start time, and OS-shell denylist).
#pragma once

#include "core/screen/apps_port.h"
#include "core/screen/linux_apps_policy.h"
#include "net/timed_wake.h"

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace satellite::screen::linuxos {

// Sends `sig` to `pid` only after re-verifying `/proc/<pid>/comm` and
// `/proc/<pid>/stat` start time and passing the OS-shell/PID-1/self denylist.
bool sendVerifiedSignalToProcess(int pid, uint64_t expectedStartTimeTicks,
                                 std::string_view expectedComm, int sig);

class LinuxAppsPort final : public IAppsPort {
  public:
    LinuxAppsPort();
    ~LinuxAppsPort() override;
    LinuxAppsPort(const LinuxAppsPort&) = delete;
    LinuxAppsPort& operator=(const LinuxAppsPort&) = delete;

    void setDiscoverLocalGames(bool enabled) override;
    std::vector<FoundApp> list() override;
    std::vector<FoundApp> library() override;
    std::optional<AppArtFile> appArt(const std::string& id, std::string_view variant) override;
    std::optional<int64_t> start(const std::string& id) override;
    void bringForward(const std::string& id) override;
    AppCloseAttempt askToClose(const std::string& id, bool force) override;
    void cancelStart(const std::string& id, bool force) override;
    void setChangeCallback(std::function<void()> changed) override;

  private:
    LinuxSteamPlan discoverSteam() const;
    std::vector<LinuxProcEntry> scanProc() const;
    LinuxSteamRuntimeSnapshot scanRuntime() const;
    std::optional<int64_t> spawnCommand(const LinuxCommand& cmd) const;
    bool waitForExit(std::chrono::milliseconds timeout);
    void armFastPoll();
    void notifyIfRunningChanged(bool running);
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
    std::atomic<bool> discoverLocalGames_{true};
    std::atomic<bool> bigPictureClosedSignal_{false};
    std::atomic<int64_t> fastPollUntilMs_{0};
    std::thread watcher_;
};

} // namespace satellite::screen::linuxos
