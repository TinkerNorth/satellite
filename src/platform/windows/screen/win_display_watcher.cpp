// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_display_watcher.h"

#include <mutex>
#include <utility>

namespace satellite::screen::win {

namespace {
constexpr UINT WM_SATELLITE_NOTIFY_CHANGE = WM_APP + 1U;
} // namespace

WinDisplayWatcher::WinDisplayWatcher() {
    watcherReadyEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
}

WinDisplayWatcher::~WinDisplayWatcher() { stop(); }

void WinDisplayWatcher::setCallback(std::function<void()> changed) {
    stop();
    bool hasCallback = false;
    {
        const std::lock_guard<TrackedMutex> lk(cbMtx_);
        callback_ = std::move(changed);
        hasCallback = static_cast<bool>(callback_);
    }
    if (hasCallback) { start(); }
}

void WinDisplayWatcher::notifyAsync() noexcept {
    const DWORD tid = watcherThreadId_.load(std::memory_order_acquire);
    if (tid != 0U) { PostThreadMessageW(tid, WM_SATELLITE_NOTIFY_CHANGE, 0U, 0); }
}

void WinDisplayWatcher::invokeCallback() {
    std::function<void()> cb;
    {
        const std::lock_guard<TrackedMutex> lk(cbMtx_);
        cb = callback_;
    }
    if (cb) { cb(); }
}

void WinDisplayWatcher::start() {
    if (!watcherReadyEvent_) return;
    ResetEvent(watcherReadyEvent_.get());
    watcherStop_.store(false, std::memory_order_release);
    watcherThreadId_.store(0U, std::memory_order_release);
    watcherThread_ = std::thread([this]() { watcherLoop(); });
    WaitForSingleObject(watcherReadyEvent_.get(), 2000U);
}

void WinDisplayWatcher::stop() noexcept {
    watcherStop_.store(true, std::memory_order_release);
    if (watcherThread_.joinable()) {
        if (watcherReadyEvent_) WaitForSingleObject(watcherReadyEvent_.get(), 2000U);
        const DWORD tid = watcherThreadId_.load(std::memory_order_acquire);
        if (tid != 0U) { PostThreadMessageW(tid, WM_QUIT, 0U, 0); }
        watcherThread_.join();
    }
    watcherThreadId_.store(0U, std::memory_order_release);
}

LRESULT CALLBACK WinDisplayWatcher::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DISPLAYCHANGE || msg == WM_DEVICECHANGE) {
        auto* self = reinterpret_cast<WinDisplayWatcher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self != nullptr) { self->invokeCallback(); }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void WinDisplayWatcher::watcherLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    watcherThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

    static constexpr const wchar_t* CLASS_NAME = L"SatelliteDisplayWatchWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = &WinDisplayWatcher::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = CLASS_NAME;
    RegisterClassW(&wc);

    // Regular hidden top-level window (never HWND_MESSAGE): message-only windows
    // do not receive broadcast WM_DISPLAYCHANGE or WM_DEVICECHANGE.
    HWND hwnd = CreateWindowExW(0, CLASS_NAME, L"", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr,
                                wc.hInstance, nullptr);
    if (hwnd != nullptr) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    if (watcherReadyEvent_) SetEvent(watcherReadyEvent_.get());

    MSG msg{};
    while (!watcherStop_.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == WM_SATELLITE_NOTIFY_CHANGE) {
            invokeCallback();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (hwnd != nullptr) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        DestroyWindow(hwnd);
    }
}

} // namespace satellite::screen::win

#endif
