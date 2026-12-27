// SPDX-License-Identifier: LGPL-3.0-or-later

// Watches $XDG_RUNTIME_DIR via inotify for compositor transitions on SteamOS and
// handheld Linux distributions (e.g. gamescope-0 <-> wayland-0 when switching
// between Gaming Mode and Desktop Mode), updating process display environment
// variables dynamically so ScreenService adapts without restarting Satellite.
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace satellite::linuxos {

class LinuxSessionWatcher {
  public:
    using Callback = std::function<void()>;

    LinuxSessionWatcher() = default;
    ~LinuxSessionWatcher();
    LinuxSessionWatcher(const LinuxSessionWatcher&) = delete;
    LinuxSessionWatcher& operator=(const LinuxSessionWatcher&) = delete;

    void start(Callback onSessionChanged);
    void stop();

  private:
    void run();
    bool refreshSessionEnvironment();

    Callback onSessionChanged_;
    std::atomic<bool> stopping_{false};
    int inotifyFd_ = -1;
    int wakePipe_[2] = {-1, -1};
    std::string lastWayland_;
    std::string lastGamescope_;
    std::thread thread_;
};

} // namespace satellite::linuxos
