// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/win_clipboard_bridge.h"

#include "core/tracked_mutex.h"

#include <winsock2.h>
#include <windows.h>

#include <sodium.h>

#include <cstring>
#include <utility>

namespace satellite::win {

namespace {

constexpr UINT WM_SATELLITE_SET_CLIPBOARD = WM_APP + 0x41U;
constexpr wchar_t CLIPBOARD_WND_CLASS[] = L"SatelliteClipboardBridgeWindow";

} // namespace

WinClipboardBridge::WinClipboardBridge(HostClipboardChangedFn onHostChanged)
    : onHostChanged_(std::move(onHostChanged)) {}

WinClipboardBridge::~WinClipboardBridge() { stop(); }

std::array<uint8_t, 32> WinClipboardBridge::hashUtf8(const std::string& utf8) noexcept {
    std::array<uint8_t, 32> digest{};
    crypto_hash_sha256(digest.data(), reinterpret_cast<const unsigned char*>(utf8.data()),
                       utf8.size());
    return digest;
}

void WinClipboardBridge::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) return;
    staThread_ = std::thread([this] { staLoop(); });
}

void WinClipboardBridge::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    const auto hwndVal = hwnd_.load(std::memory_order_acquire);
    if (hwndVal != 0U) PostMessageW(reinterpret_cast<HWND>(hwndVal), WM_CLOSE, 0, 0);
    if (staThread_.joinable()) staThread_.join();
    hwnd_.store(0U, std::memory_order_release);
}

void WinClipboardBridge::onClientClipboard(uint32_t /*token*/, const ClipboardMessage& msg) {
    if (msg.mimeType != CLIPBOARD_MIME_TEXT_PLAIN || msg.chunkTotal == 0U ||
        msg.chunkIdx >= msg.chunkTotal) {
        return;
    }

    bool readyToApply = false;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (msg.chunkIdx == 0U || msg.transferId != reassemblyTransferId_) {
            reassemblyTransferId_ = msg.transferId;
            reassemblyExpectedChunks_ = msg.chunkTotal;
            reassemblyReceivedChunks_ = 0U;
            reassemblyBuffer_.clear();
        }
        if (msg.chunkIdx != reassemblyReceivedChunks_) return;
        const std::string_view piece = msg.chunk();
        if (reassemblyBuffer_.size() + piece.size() > MAX_CLIPBOARD_UTF8_BYTES) {
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
            return;
        }
        reassemblyBuffer_.append(piece.data(), piece.size());
        reassemblyReceivedChunks_++;
        if (reassemblyReceivedChunks_ == reassemblyExpectedChunks_) {
            pendingWriteUtf8_ = std::move(reassemblyBuffer_);
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
            hasPendingWrite_ = true;
            readyToApply = true;
        }
    }

    if (readyToApply) {
        const auto hwndVal = hwnd_.load(std::memory_order_acquire);
        if (hwndVal != 0U) {
            PostMessageW(reinterpret_cast<HWND>(hwndVal), WM_SATELLITE_SET_CLIPBOARD, 0, 0);
        }
    }
}

void WinClipboardBridge::applyPendingToSystemClipboard() {
    std::string utf8;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (!hasPendingWrite_) return;
        utf8 = std::move(pendingWriteUtf8_);
        pendingWriteUtf8_.clear();
        hasPendingWrite_ = false;
        lastInjectedHash_ = hashUtf8(utf8);
        hasLastInjectedHash_ = true;
    }

    const int wideLen =
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wideLen < 0) return;

    const auto hwndVal = hwnd_.load(std::memory_order_acquire);
    if (OpenClipboard(reinterpret_cast<HWND>(hwndVal)) == FALSE) return;
    EmptyClipboard();
    const SIZE_T allocBytes = (static_cast<SIZE_T>(wideLen) + 1U) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, allocBytes);
    if (mem != nullptr) {
        auto* dst = static_cast<wchar_t*>(GlobalLock(mem));
        if (dst != nullptr) {
            if (wideLen > 0) {
                MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst,
                                    wideLen);
            }
            dst[wideLen] = L'\0';
            GlobalUnlock(mem);
            if (SetClipboardData(CF_UNICODETEXT, mem) == nullptr) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

void WinClipboardBridge::handleHostClipboardUpdate() {
    if (!onHostChanged_) return;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) return;

    const auto hwndVal = hwnd_.load(std::memory_order_acquire);
    if (OpenClipboard(reinterpret_cast<HWND>(hwndVal)) == FALSE) return;
    std::string utf8;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT); data != nullptr) {
        if (const auto* text = static_cast<const wchar_t*>(GlobalLock(data)); text != nullptr) {
            const int utf8Len =
                WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (utf8Len > 1 && static_cast<size_t>(utf8Len - 1) <= MAX_CLIPBOARD_UTF8_BYTES) {
                utf8.resize(static_cast<size_t>(utf8Len - 1));
                WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), utf8Len - 1, nullptr,
                                    nullptr);
            }
            GlobalUnlock(data);
        }
    }
    CloseClipboard();

    if (utf8.empty()) return;
    const std::array<uint8_t, 32> digest = hashUtf8(utf8);
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (hasLastInjectedHash_ && digest == lastInjectedHash_) return;
    }
    onHostChanged_(utf8);
}

void WinClipboardBridge::staLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    WNDCLASSW wc{};
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        auto* self = reinterpret_cast<WinClipboardBridge*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        if (self != nullptr) {
            if (msg == WM_SATELLITE_SET_CLIPBOARD) {
                self->applyPendingToSystemClipboard();
                return 0;
            }
            if (msg == WM_CLIPBOARDUPDATE) {
                self->handleHostClipboardUpdate();
                return 0;
            }
            if (msg == WM_CLOSE) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (msg == WM_DESTROY) {
                PostQuitMessage(0);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = CLIPBOARD_WND_CLASS;
    (void)RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0U, CLIPBOARD_WND_CLASS, L"", 0U, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                wc.hInstance, this);
    if (hwnd == nullptr) return;
    hwnd_.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_release);
    (void)AddClipboardFormatListener(hwnd);

    MSG msg{};
    while (running_.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0U, 0U) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    (void)RemoveClipboardFormatListener(hwnd);
    hwnd_.store(0U, std::memory_order_release);
}

} // namespace satellite::win

#endif
