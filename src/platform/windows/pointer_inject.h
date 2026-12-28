// SPDX-License-Identifier: LGPL-3.0-or-later

// Host-global relative pointer injection shared by the Windows gamepad
// adapters. Independent of any driver bus, so it works with no controllers
// plugged; the caller owns the button-state atomics so repeated frames only
// inject edges.
#pragma once

#include <winsock2.h>
#include <windows.h>

#include <array>
#include <atomic>
#include <functional>
#include <string>
#include <string_view>

#include "core/hid_key_map.h"
#include "core/pointer_frame.h"
#include "core/screen/display_rect_mailbox.h"

struct RelMouseButtonState {
    std::atomic<bool> left{false};
    std::atomic<bool> right{false};
    std::atomic<bool> middle{false};
    std::atomic<bool> back{false};
    std::atomic<bool> forward{false};
    std::atomic<bool> refusedRun{false};
};

struct InjectedKeyboardState {
    std::array<std::atomic<bool>, 256> pressed{};
};

struct PendingPointerRefusal {
    std::atomic<bool> pending{false};
    std::atomic<unsigned> requested{0U};
    std::atomic<unsigned> injected{0U};
    std::atomic<unsigned long> error{0UL};
};

inline PendingPointerRefusal g_pendingPointerRefusal;
inline std::function<void(const std::string&)> g_pointerInjectDiagnostic;

inline std::string pointerRefusalMessage(unsigned requested, unsigned injected, unsigned long error,
                                         const std::string& foregroundOwner) {
    std::string msg = "SendInput injected " + std::to_string(injected) + " of " +
                      std::to_string(requested) + " pointer events (Win32 error " +
                      std::to_string(error) + ")";
    if (error == ERROR_ACCESS_DENIED) {
        msg += "; Windows discards injected input while the foreground window belongs to a "
               "process with higher privileges than Satellite";
    }
    if (!foregroundOwner.empty()) msg += "; foreground window: " + foregroundOwner;
    return msg;
}

inline std::string pointerInjectNarrow(const wchar_t* text, int length) {
    if (length <= 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), n, nullptr, nullptr);
    return out;
}

inline std::string describeForegroundWindowOwner() {
    const HWND hwnd = GetForegroundWindow();
    if (hwnd == nullptr) return "none";
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    std::string owner = "pid " + std::to_string(pid);
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process != nullptr) {
        wchar_t path[MAX_PATH] = {};
        DWORD length = MAX_PATH;
        if ((QueryFullProcessImageNameW(process, 0, path, &length) != 0) && length > 0) {
            const std::wstring full(path, length);
            const size_t slash = full.find_last_of(L"\\/");
            const std::wstring name = slash == std::wstring::npos ? full : full.substr(slash + 1);
            owner = pointerInjectNarrow(name.c_str(), static_cast<int>(name.size())) + " (" +
                    owner + ")";
        }
        CloseHandle(process);
    } else {
        owner += ", not queryable from Satellite's unelevated process";
    }
    wchar_t title[128] = {};
    const int titleLength = GetWindowTextW(hwnd, title, 128);
    if (titleLength > 0) owner += " titled '" + pointerInjectNarrow(title, titleLength) + "'";
    return owner;
}

// Invoked on ThreadRole::Maintenance (never on ThreadRole::Pointer) so
// OpenProcess / GetWindowTextW / string formatting stay off the pointer hot path.
inline void flushPointerInjectDiagnostic() {
    if (!g_pendingPointerRefusal.pending.exchange(false, std::memory_order_acq_rel)) return;
    if (!g_pointerInjectDiagnostic) return;
    const unsigned requested = g_pendingPointerRefusal.requested.load(std::memory_order_acquire);
    const unsigned injected = g_pendingPointerRefusal.injected.load(std::memory_order_acquire);
    const unsigned long error = g_pendingPointerRefusal.error.load(std::memory_order_acquire);
    g_pointerInjectDiagnostic(
        pointerRefusalMessage(requested, injected, error, describeForegroundWindowOwner()));
}

inline INPUT pointerInput(const satellite::PointerEvent& event) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    switch (event.kind) {
    case satellite::PointerEventKind::Move:
        input.mi.dx = event.x;
        input.mi.dy = event.y;
        input.mi.dwFlags = MOUSEEVENTF_MOVE;
        break;
    case satellite::PointerEventKind::LeftButton:
        input.mi.dwFlags = event.pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        break;
    case satellite::PointerEventKind::RightButton:
        input.mi.dwFlags = event.pressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        break;
    case satellite::PointerEventKind::MiddleButton:
        input.mi.dwFlags = event.pressed ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        break;
    case satellite::PointerEventKind::Wheel:
        input.mi.mouseData = static_cast<DWORD>(event.y);
        input.mi.dwFlags = MOUSEEVENTF_WHEEL;
        break;
    }
    return input;
}

inline bool injectRelativeMouseEx(RelMouseButtonState& state, const int dx, const int dy,
                                  const MouseButtons& buttons, const int wheelV, const int wheelH) {
    const MouseButtons before{state.left.load(), state.right.load(), state.middle.load(),
                              state.back.load(), state.forward.load()};
    const auto frame = satellite::planPointerFrame(before, buttons, dx, dy, wheelV);
    std::array<INPUT, 8> inputs{};
    size_t count = 0;
    for (size_t i = 0; i < frame.count; i++) inputs[count++] = pointerInput(frame.events[i]);
    if (buttons.back != before.back) {
        INPUT inp{};
        inp.type = INPUT_MOUSE;
        inp.mi.mouseData = XBUTTON1;
        inp.mi.dwFlags = buttons.back ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        inputs[count++] = inp;
    }
    if (buttons.forward != before.forward) {
        INPUT inp{};
        inp.type = INPUT_MOUSE;
        inp.mi.mouseData = XBUTTON2;
        inp.mi.dwFlags = buttons.forward ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        inputs[count++] = inp;
    }
    if (wheelH != 0) {
        INPUT inp{};
        inp.type = INPUT_MOUSE;
        inp.mi.mouseData = static_cast<DWORD>(wheelH);
        inp.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        inputs[count++] = inp;
    }
    if (count == 0) return true;
    const UINT requested = static_cast<UINT>(count);
    const UINT injected = SendInput(requested, inputs.data(), sizeof(INPUT));
    const DWORD error = GetLastError();
    const MouseButtons accepted = satellite::pointerButtonsAfter(frame, injected);
    state.left.store(accepted.left);
    state.right.store(accepted.right);
    state.middle.store(accepted.middle);
    if (injected == requested) {
        state.back.store(buttons.back);
        state.forward.store(buttons.forward);
        state.refusedRun.store(false, std::memory_order_relaxed);
        return true;
    }
    // Defer Win32 foreground-window inspection and logging to Maintenance.
    if (!state.refusedRun.exchange(true, std::memory_order_relaxed)) {
        g_pendingPointerRefusal.requested.store(requested, std::memory_order_relaxed);
        g_pendingPointerRefusal.injected.store(injected, std::memory_order_relaxed);
        g_pendingPointerRefusal.error.store(error, std::memory_order_relaxed);
        g_pendingPointerRefusal.pending.store(true, std::memory_order_release);
    }
    return false;
}

inline bool injectRelativeMouse(RelMouseButtonState& state, const int dx, const int dy,
                                const MouseButtons& buttons, const int wheelV) {
    return injectRelativeMouseEx(state, dx, dy, buttons, wheelV, 0);
}

inline bool injectAbsolutePointerOnDisplay(RelMouseButtonState& state, uint32_t displayKey,
                                           uint16_t xNorm, uint16_t yNorm,
                                           const MouseButtons& buttons, uint8_t flags = 0x07U,
                                           int wheelV = 0, int wheelH = 0) {
    std::array<INPUT, 8> inputs{};
    struct PendingButtonCommit {
        size_t inputIndex = 0;
        std::atomic<bool>* target = nullptr;
        bool nextValue = false;
    };
    std::array<PendingButtonCommit, 5> pendingButtons{};
    size_t pendingBtnCount = 0;
    size_t count = 0;

    if ((flags & POINTER_ABS_FLAG_HAS_MOVE) != 0U) {
        uint16_t vdeskX = xNorm;
        uint16_t vdeskY = yNorm;
        satellite::screen::DisplayTopologySnapshot snap{};
        if (satellite::screen::globalDisplayRectTable().read(snap) && snap.count > 0U) {
            const satellite::screen::VirtualDeskNorm projected =
                satellite::screen::projectNormToVirtualDesk(snap, displayKey, xNorm, yNorm);
            vdeskX = projected.x;
            vdeskY = projected.y;
        }
        INPUT move{};
        move.type = INPUT_MOUSE;
        move.mi.dx = static_cast<LONG>(vdeskX);
        move.mi.dy = static_cast<LONG>(vdeskY);
        move.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        inputs[count++] = move;
    }

    if ((flags & POINTER_ABS_FLAG_HAS_BUTTONS) != 0U) {
        auto addBtn = [&](std::atomic<bool>& cur, bool next, DWORD downFlag, DWORD upFlag,
                          DWORD mouseData = 0) {
            if (cur.load(std::memory_order_relaxed) == next) return;
            INPUT inp{};
            inp.type = INPUT_MOUSE;
            inp.mi.dwFlags = next ? downFlag : upFlag;
            inp.mi.mouseData = mouseData;
            pendingButtons[pendingBtnCount++] = PendingButtonCommit{count, &cur, next};
            inputs[count++] = inp;
        };
        addBtn(state.left, buttons.left, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP);
        addBtn(state.right, buttons.right, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP);
        addBtn(state.middle, buttons.middle, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP);
        addBtn(state.back, buttons.back, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1);
        addBtn(state.forward, buttons.forward, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2);
    }

    if ((flags & POINTER_ABS_FLAG_HAS_SCROLL) != 0U) {
        if (wheelV != 0) {
            INPUT inp{};
            inp.type = INPUT_MOUSE;
            inp.mi.mouseData = static_cast<DWORD>(wheelV);
            inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
            inputs[count++] = inp;
        }
        if (wheelH != 0) {
            INPUT inp{};
            inp.type = INPUT_MOUSE;
            inp.mi.mouseData = static_cast<DWORD>(wheelH);
            inp.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            inputs[count++] = inp;
        }
    }

    if (count == 0) return true;
    const UINT requested = static_cast<UINT>(count);
    const UINT injected = SendInput(requested, inputs.data(), sizeof(INPUT));
    const DWORD error = GetLastError();

    // Commit button atomics strictly for events actually injected by Win32
    // (SAT-P0-5: prevents desynced stuck buttons when UIPI rejects SendInput).
    for (size_t i = 0; i < pendingBtnCount; ++i) {
        if (pendingButtons[i].inputIndex < injected) {
            pendingButtons[i].target->store(pendingButtons[i].nextValue, std::memory_order_relaxed);
        }
    }

    if (injected == requested) {
        state.refusedRun.store(false, std::memory_order_relaxed);
        return true;
    }
    if (!state.refusedRun.exchange(true, std::memory_order_relaxed)) {
        g_pendingPointerRefusal.requested.store(requested, std::memory_order_relaxed);
        g_pendingPointerRefusal.injected.store(injected, std::memory_order_relaxed);
        g_pendingPointerRefusal.error.store(error, std::memory_order_relaxed);
        g_pendingPointerRefusal.pending.store(true, std::memory_order_release);
    }
    return false;
}

inline bool injectAbsolutePointer(RelMouseButtonState& state, uint16_t xNorm, uint16_t yNorm,
                                  const MouseButtons& buttons, uint8_t flags = 0x07U,
                                  int wheelV = 0, int wheelH = 0) {
    return injectAbsolutePointerOnDisplay(state, 0U, xNorm, yNorm, buttons, flags, wheelV, wheelH);
}

inline bool injectKeyboard(InjectedKeyboardState& kbd, uint16_t hidUsage, uint8_t flags) {
    const satellite::WinScanCode sc = satellite::hidUsageToWinScanCode(hidUsage);
    if (sc.scan == 0) return false;
    const bool down = (flags & KEYBOARD_FLAG_DOWN) != 0U;
    INPUT inp{};
    inp.type = INPUT_KEYBOARD;
    inp.ki.wScan = sc.scan;
    inp.ki.dwFlags = KEYEVENTF_SCANCODE | (sc.extended ? KEYEVENTF_EXTENDEDKEY : 0U) |
                     (down ? 0U : KEYEVENTF_KEYUP);
    if (hidUsage < kbd.pressed.size()) kbd.pressed[hidUsage].store(down, std::memory_order_relaxed);
    return SendInput(1U, &inp, sizeof(INPUT)) == 1U;
}

inline void releaseAllInjectedKeys(InjectedKeyboardState& kbd) {
    for (uint16_t usage = 0; usage < static_cast<uint16_t>(kbd.pressed.size()); ++usage) {
        if (kbd.pressed[usage].exchange(false, std::memory_order_acq_rel)) {
            const satellite::WinScanCode sc = satellite::hidUsageToWinScanCode(usage);
            if (sc.scan == 0) continue;
            INPUT inp{};
            inp.type = INPUT_KEYBOARD;
            inp.ki.wScan = sc.scan;
            inp.ki.dwFlags =
                KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP | (sc.extended ? KEYEVENTF_EXTENDEDKEY : 0U);
            (void)SendInput(1U, &inp, sizeof(INPUT));
        }
    }
}

inline bool injectUnicodeText(std::string_view utf8) {
    if (utf8.empty()) return true;
    // Fixed stack scratch avoids per-packet heap allocations on PointerWorker.
    constexpr size_t MAX_WIDE_CHUNK = 256U;
    std::array<wchar_t, MAX_WIDE_CHUNK> wide{};
    std::array<INPUT, MAX_WIDE_CHUNK * 2U> inputs{};
    const int wideLen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                            wide.data(), static_cast<int>(wide.size()));
    if (wideLen <= 0) return false;
    size_t count = 0U;
    for (int i = 0; i < wideLen; ++i) {
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = static_cast<WORD>(wide[static_cast<size_t>(i)]);
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down;
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        inputs[count++] = down;
        inputs[count++] = up;
    }
    return SendInput(static_cast<UINT>(count), inputs.data(), sizeof(INPUT)) ==
           static_cast<UINT>(count);
}
