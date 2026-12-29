// SPDX-License-Identifier: LGPL-3.0-or-later

// Standalone cold-path Windows display hotplug/mode-change watcher.
// Runs a hidden top-level HWND message loop (never HWND_MESSAGE, which misses
// broadcast WM_DISPLAYCHANGE / WM_DEVICECHANGE) strictly on ThreadRole::Background.
#pragma once

#ifdef _WIN32

#include "core/tracked_mutex.h"
#include "platform/windows/screen/win_com.h"

#include <atomic>
#include <functional>
#include <thread>

namespace satellite::screen::win {

class WinDisplayWatcher {
  public:
    WinDisplayWatcher();
    ~WinDisplayWatcher();
    WinDisplayWatcher(const WinDisplayWatcher&) = delete;
    WinDisplayWatcher& operator=(const WinDisplayWatcher&) = delete;

    void setCallback(std::function<void()> changed);
    void notifyAsync() noexcept;
    void invokeCallback();

  private:
    void start();
    void stop() noexcept;
    void watcherLoop();
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    mutable TrackedMutex cbMtx_{"win.picture.cb"};
    std::function<void()> callback_;
    std::thread watcherThread_;
    std::atomic<DWORD> watcherThreadId_{0U};
    std::atomic<bool> watcherStop_{false};
    UniqueHandle watcherReadyEvent_;
};

} // namespace satellite::screen::win

#endif
