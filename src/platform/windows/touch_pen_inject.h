// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows multi-touch (MSG_TOUCH 0x001D) and stylus/pen (MSG_PEN 0x001E)
// injection executed strictly on ThreadRole::Pointer with zero locks and zero
// per-packet heap allocations.
#pragma once

#include <winsock2.h>
#include <windows.h>

#include "core/screen/display_rect_mailbox.h"
#include "core/types.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace satellite::win {

class TouchPenInjector {
  public:
    TouchPenInjector() noexcept = default;
    ~TouchPenInjector() { shutdown(); }
    TouchPenInjector(const TouchPenInjector&) = delete;
    TouchPenInjector& operator=(const TouchPenInjector&) = delete;

    void shutdown() noexcept {
        if (penDevice_ != nullptr && destroySynthFn_ != nullptr) {
            destroySynthFn_(penDevice_);
            penDevice_ = nullptr;
        }
    }

    bool submitTouch(const TouchReport& report, uint32_t displayKey = 0U) noexcept {
        if (report.contactCount == 0U) return true;
        if (!ensureTouchInitialized()) return false;

        const size_t count = std::min<size_t>(report.contactCount, MAX_CONTACTS);
        std::array<POINTER_TOUCH_INFO, MAX_CONTACTS> contacts{};
        for (size_t i = 0U; i < count; ++i) {
            const TouchPoint& src = report.points[i];
            POINTER_TOUCH_INFO& dst = contacts[i];
            dst.pointerInfo.pointerType = PT_TOUCH;
            dst.pointerInfo.pointerId = src.pointerId;
            const POINT pt = projectPoint(displayKey, src.xNorm, src.yNorm);
            dst.pointerInfo.ptPixelLocation = pt;
            dst.pointerInfo.pointerFlags = touchFlagsFor(src.eventType);
            dst.touchFlags = TOUCH_FLAG_NONE;
            dst.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
            if (src.rotationDeg != 0xFFU) {
                dst.touchMask |= TOUCH_MASK_ORIENTATION;
                dst.orientation = static_cast<UINT32>(src.rotationDeg) * 2U;
            }
            const LONG radius = src.contactRadius > 0U ? static_cast<LONG>(src.contactRadius) : 4L;
            dst.rcContact.left = pt.x - radius;
            dst.rcContact.right = pt.x + radius;
            dst.rcContact.top = pt.y - radius;
            dst.rcContact.bottom = pt.y + radius;
            // Win32 touch pressure is 0..1024.
            dst.pressure = static_cast<UINT32>(src.pressure) * 1024U / 65535U;
        }
        return InjectTouchInput(static_cast<UINT32>(count), contacts.data()) != FALSE;
    }

    bool submitPen(const PenReport& report, uint32_t displayKey = 0U) noexcept {
        if (!ensurePenInitialized()) return false;

        POINTER_TYPE_INFO info{};
        info.type = PT_PEN;
        POINTER_PEN_INFO& pen = info.penInfo;
        pen.pointerInfo.pointerType = PT_PEN;
        pen.pointerInfo.pointerId = 1U;
        pen.pointerInfo.ptPixelLocation = projectPoint(displayKey, report.xNorm, report.yNorm);
        pen.pointerInfo.pointerFlags = penPointerFlagsFor(report.eventType);
        pen.penFlags = PEN_FLAG_NONE;
        const auto tool = static_cast<uint8_t>(report.toolAndBtns & 0x0FU);
        if (tool == 2U || (report.toolAndBtns & 0x80U) != 0U) {
            pen.penFlags |= PEN_FLAG_INVERTED | PEN_FLAG_ERASER;
        }
        if ((report.toolAndBtns & 0x20U) != 0U) pen.penFlags |= PEN_FLAG_BARREL;

        pen.penMask = PEN_MASK_PRESSURE;
        pen.pressure = static_cast<UINT32>(report.pressure) * 1024U / 65535U;
        if (report.tiltXDeg != 0x7FFF) {
            pen.penMask |= PEN_MASK_TILT_X;
            pen.tiltX = std::clamp<INT32>(report.tiltXDeg, -90, 90);
        }
        if (report.tiltYDeg != 0x7FFF) {
            pen.penMask |= PEN_MASK_TILT_Y;
            pen.tiltY = std::clamp<INT32>(report.tiltYDeg, -90, 90);
        }
        if (report.rotationDeg != 0xFFFFU) {
            pen.penMask |= PEN_MASK_ROTATION;
            pen.rotation = static_cast<UINT32>(report.rotationDeg % 360U);
        }
        return injectSynthFn_(penDevice_, &info, 1U) != FALSE;
    }

  private:
    static constexpr size_t MAX_CONTACTS = 10U;

    using CreateSyntheticPointerDeviceFn = HSYNTHETICPOINTERDEVICE(WINAPI*)(POINTER_INPUT_TYPE,
                                                                            ULONG,
                                                                            POINTER_FEEDBACK_MODE);
    using InjectSyntheticPointerInputFn = BOOL(WINAPI*)(HSYNTHETICPOINTERDEVICE,
                                                        const POINTER_TYPE_INFO*, UINT32);
    using DestroySyntheticPointerDeviceFn = VOID(WINAPI*)(HSYNTHETICPOINTERDEVICE);

    static POINT projectPoint(uint32_t displayKey, uint16_t xNorm, uint16_t yNorm) noexcept {
        satellite::screen::DisplayTopologySnapshot snap{};
        if (satellite::screen::globalDisplayRectTable().read(snap) && snap.count > 0U) {
            if (const auto* entry = satellite::screen::findDisplayRect(snap, displayKey)) {
                const auto px = satellite::screen::projectNormToDisplayPixel(*entry, xNorm, yNorm);
                return POINT{static_cast<LONG>(px.x), static_cast<LONG>(px.y)};
            }
        }
        const int w = std::max(GetSystemMetrics(SM_CXSCREEN), 1);
        const int h = std::max(GetSystemMetrics(SM_CYSCREEN), 1);
        const LONG x =
            static_cast<LONG>((static_cast<int64_t>(xNorm) * (w - 1) + 32767LL) / 65535LL);
        const LONG y =
            static_cast<LONG>((static_cast<int64_t>(yNorm) * (h - 1) + 32767LL) / 65535LL);
        return POINT{x, y};
    }

    static POINTER_FLAGS touchFlagsFor(uint8_t eventType) noexcept {
        switch (eventType) {
        case 1U: // down
            return POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        case 2U: // move
            return POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        case 3U: // up
            return POINTER_FLAG_UP;
        case 4U: // cancel
            return POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
        case 5U: // hover
            return POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE;
        default:
            return POINTER_FLAG_UPDATE;
        }
    }

    static POINTER_FLAGS penPointerFlagsFor(uint8_t eventType) noexcept {
        switch (eventType) {
        case 1U: // down
            return POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        case 2U: // move (in contact)
            return POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        case 3U: // up
            return POINTER_FLAG_UP | POINTER_FLAG_INRANGE;
        case 4U: // hover
            return POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE;
        case 5U: // leave
            return POINTER_FLAG_UPDATE;
        case 6U: // cancel
            return POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
        default:
            return POINTER_FLAG_UPDATE;
        }
    }

    bool ensureTouchInitialized() noexcept {
        if (touchInitialized_) return true;
        if (touchInitAttempted_) return false;
        touchInitAttempted_ = true;
        touchInitialized_ = InitializeTouchInjection(static_cast<UINT32>(MAX_CONTACTS),
                                                     TOUCH_FEEDBACK_DEFAULT) != FALSE;
        return touchInitialized_;
    }

    bool ensurePenInitialized() noexcept {
        if (penDevice_ != nullptr) return true;
        if (penInitAttempted_) return false;
        penInitAttempted_ = true;
        const HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32 == nullptr) return false;
        using Anything = void (*)();
        const auto createFn = reinterpret_cast<CreateSyntheticPointerDeviceFn>(
            reinterpret_cast<Anything>(GetProcAddress(user32, "CreateSyntheticPointerDevice")));
        injectSynthFn_ = reinterpret_cast<InjectSyntheticPointerInputFn>(
            reinterpret_cast<Anything>(GetProcAddress(user32, "InjectSyntheticPointerInput")));
        destroySynthFn_ = reinterpret_cast<DestroySyntheticPointerDeviceFn>(
            reinterpret_cast<Anything>(GetProcAddress(user32, "DestroySyntheticPointerDevice")));
        if (createFn == nullptr || injectSynthFn_ == nullptr || destroySynthFn_ == nullptr) {
            return false;
        }
        penDevice_ = createFn(PT_PEN, 1U, POINTER_FEEDBACK_DEFAULT);
        return penDevice_ != nullptr;
    }

    bool touchInitAttempted_ = false;
    bool touchInitialized_ = false;
    bool penInitAttempted_ = false;
    HSYNTHETICPOINTERDEVICE penDevice_ = nullptr;
    InjectSyntheticPointerInputFn injectSynthFn_ = nullptr;
    DestroySyntheticPointerDeviceFn destroySynthFn_ = nullptr;
};

} // namespace satellite::win
