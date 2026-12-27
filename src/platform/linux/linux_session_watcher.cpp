// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/linux_session_watcher.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

namespace satellite::linuxos {

namespace {

bool socketExists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

std::string envStr(const char* key) {
    const char* v = std::getenv(key);
    return v != nullptr ? std::string(v) : std::string();
}

} // namespace

LinuxSessionWatcher::~LinuxSessionWatcher() { stop(); }

void LinuxSessionWatcher::start(Callback onSessionChanged) {
    if (thread_.joinable()) return;
    const std::string runtimeDir = envStr("XDG_RUNTIME_DIR");
    if (runtimeDir.empty()) return;

    inotifyFd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotifyFd_ < 0) return;
    if (::inotify_add_watch(inotifyFd_, runtimeDir.c_str(),
                            IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM) < 0) {
        ::close(inotifyFd_);
        inotifyFd_ = -1;
        return;
    }
    if (::pipe2(wakePipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
        ::close(inotifyFd_);
        inotifyFd_ = -1;
        return;
    }
    onSessionChanged_ = std::move(onSessionChanged);
    lastWayland_ = envStr("WAYLAND_DISPLAY");
    lastGamescope_ = envStr("GAMESCOPE_WAYLAND_DISPLAY");
    stopping_.store(false, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void LinuxSessionWatcher::stop() {
    stopping_.store(true, std::memory_order_release);
    if (wakePipe_[1] >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(wakePipe_[1], &byte, 1);
        (void)ignored;
    }
    if (thread_.joinable()) thread_.join();
    if (inotifyFd_ >= 0) {
        ::close(inotifyFd_);
        inotifyFd_ = -1;
    }
    for (int& fd : wakePipe_) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

bool LinuxSessionWatcher::refreshSessionEnvironment() {
    const std::string runtimeDir = envStr("XDG_RUNTIME_DIR");
    if (runtimeDir.empty()) return false;

    const bool hasGamescope = socketExists(runtimeDir + "/gamescope-0");
    const bool hasWayland0 = socketExists(runtimeDir + "/wayland-0");

    std::string nextGamescope = hasGamescope ? "gamescope-0" : "";
    std::string nextWayland;
    if (hasGamescope && !hasWayland0) {
        nextWayland = "gamescope-0";
    } else if (hasWayland0) {
        nextWayland = "wayland-0";
    } else {
        nextWayland = envStr("WAYLAND_DISPLAY");
    }

    if (nextGamescope == lastGamescope_ && nextWayland == lastWayland_) return false;
    lastGamescope_ = nextGamescope;
    lastWayland_ = nextWayland;

    if (!nextGamescope.empty()) {
        ::setenv("GAMESCOPE_WAYLAND_DISPLAY", nextGamescope.c_str(), 1);
    } else {
        ::unsetenv("GAMESCOPE_WAYLAND_DISPLAY");
    }
    if (!nextWayland.empty()) {
        ::setenv("WAYLAND_DISPLAY", nextWayland.c_str(), 1);
        ::setenv("XDG_SESSION_TYPE", "wayland", 1);
    }
    if (hasGamescope && !hasWayland0) {
        ::setenv("XDG_CURRENT_DESKTOP", "gamescope", 1);
    } else if (hasWayland0 && envStr("XDG_CURRENT_DESKTOP") == "gamescope") {
        ::setenv("XDG_CURRENT_DESKTOP", "KDE", 1);
    }
    return true;
}

void LinuxSessionWatcher::run() {
    alignas(struct inotify_event) char buf[2048];
    struct pollfd pfds[2]{};
    pfds[0].fd = inotifyFd_;
    pfds[0].events = POLLIN;
    pfds[1].fd = wakePipe_[0];
    pfds[1].events = POLLIN;

    while (!stopping_.load(std::memory_order_acquire)) {
        const int rc = ::poll(pfds, 2, -1);
        if (rc <= 0) continue;
        if ((static_cast<unsigned>(pfds[1].revents) & static_cast<unsigned>(POLLIN)) != 0U) break;
        if ((static_cast<unsigned>(pfds[0].revents) & static_cast<unsigned>(POLLIN)) != 0U) {
            bool relevant = false;
            for (;;) {
                const ssize_t n = ::read(inotifyFd_, buf, sizeof(buf));
                if (n <= 0) break;
                ssize_t off = 0;
                while (off < n) {
                    const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + off);
                    if (ev->len > 0 && (std::strncmp(ev->name, "gamescope-", 10) == 0 ||
                                        std::strncmp(ev->name, "wayland-", 8) == 0)) {
                        relevant = true;
                    }
                    off += static_cast<ssize_t>(sizeof(struct inotify_event) + ev->len);
                }
            }
            if (relevant && refreshSessionEnvironment() && onSessionChanged_) {
                onSessionChanged_();
            }
        }
    }
}

} // namespace satellite::linuxos
