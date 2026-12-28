// SPDX-License-Identifier: LGPL-3.0-or-later
// Virtual DualShock 4 backend via IOHIDUserDevice (macOS 10.15+). Each plugged
// serial publishes a kernel HID device carrying the DS4 v2 descriptor from
// ds4_report.h; macOS's native DualShock support and GameController.framework
// adopt it like real hardware, so games get sticks/buttons/triggers plus
// rumble, lightbar, touchpad, and motion with no per-game work.
//
// Entitlement: creating the kernel device requires
// com.apple.developer.hid.virtual.device (assumed granted for production
// builds). runtimeAvailable() probes ONCE per process by attempting a minimal
// create; unentitled processes (dev machines, CI) get the historical inert
// stub behavior: ensureBusOpen() false, plugs refused, submits dropped, and
// probeBackend() reporting exactly the pre-backend values (macHidBackendStatus
// below). Builds against SDKs without the IOHIDUserDevice header compile a
// stub with identical behavior.
//
// Slot identity: BOTH pluginDevice (Xbox) and pluginDeviceDS4 publish the same
// DS4 v2 hardware identity. macOS has no in-box driver for an XUSB-shaped HID
// device, so a DS4 is the one identity the whole mac game stack adopts; the
// slot keeps its declared family (isDS4) to gate motion/touchpad/battery
// routing exactly like the ViGEm and uinput adapters, and appliedType
// semantics in SessionService are untouched.
//
// Locking protocol:
//   - Slots live in a fixed flat array indexed by serial (1..MAX_BACKEND_CONTROLLERS),
//     matching ViGEmAdapter and Linux GamepadAdapter. Each slot publishes its
//     liveness through atomic `plugged` + `isDS4`.
//   - Hot-path submits (submitReport, submitMotion, submitBattery, submitTouchpad)
//     and queries (isDevicePlugged, motionBackendOk) take ZERO locks: the single
//     Receive thread owns per-slot pack state while plugged, and SessionService's
//     RxEpoch quiescent wait guarantees unplugDevice never overlaps a submit.
//   - mtx_ serializes plug/unplug/closeBus lifecycle and the quarantine list.
//   - The rumble/lightbar callbacks live in a shared CallbackHub with its own
//     mutex; kernel blocks capture the hub WEAKLY and never `this`. A
//     cancel-timeout quarantine leaks the device (and its blocks) past
//     adapter destruction, so a late set-report must find an expired hub and
//     no-op instead of touching a destroyed adapter.
//   - The set-report block (rumble/lightbar, on the slot's dispatch queue)
//     takes the hub mutex only to snapshot the callbacks, then invokes them
//     with the lock DROPPED, so a callback can re-enter the adapter without
//     deadlock.
//   - Teardown clears `plugged` under mtx_, extracts the IOKit handles, then
//     cancels the device and waits for its cancel handler OUTSIDE mtx_. An
//     unconfirmed cancel (timeout) returns false from unplugDevice so
//     SessionService quarantines the serial; the device moves to quarantined_
//     using a pre-allocated node so closeBus never allocates.
#pragma once

#include "core/gamepad_backend.h"
#include "core/ports.h"
#include "core/tracked_mutex.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

// Compile-time availability of the IOHIDUserDevice API (public since macOS
// 10.15; the header moved between hid/ and hidsystem/ across SDKs). Without
// it the .cpp builds a stub whose behavior is identical to the historical
// inert macOS backend, so the build never breaks on older SDKs. IOKit itself
// is only included by the .cpp; this header stays IOKit-free.
#if defined(__APPLE__) && (__has_include(<IOKit/hidsystem/IOHIDUserDevice.h>) ||                   \
                           __has_include(<IOKit/hid/IOHIDUserDevice.h>))
#define SATELLITE_HAS_IOHIDUSERDEVICE 1
#else
#define SATELLITE_HAS_IOHIDUSERDEVICE 0
#endif

// Probe outcome for probeBackend(), split out as a pure seam so tests pin BOTH
// branches without an entitled machine. The unavailable branch MUST stay
// byte-identical to the historical macOS stub (web UI hides the backend panel
// on supported == false and clients see backendUnavailable apply results).
inline BackendStatus macHidBackendStatus(bool hidVirtualDeviceAvailable) {
    BackendStatus status;
    if (hidVirtualDeviceAvailable) {
        status.id = BACKEND_ID_MAC_HID;
        status.supported = true;
        status.available = true;
        status.errorCode = nullptr;
    } else {
        status.id = BACKEND_ID_NONE;
        status.supported = false;
        status.available = false;
        status.errorCode = nullptr;
    }
    return status;
}

class MacHidGamepadAdapter : public IGamepadPort {
  public:
    MacHidGamepadAdapter();
    ~MacHidGamepadAdapter() override;

    // One-shot per-process capability probe (cached): attempts a minimal
    // vendor-page IOHIDUserDevice create and releases it immediately. False
    // when the SDK header was absent at build time or the process lacks the
    // HID virtual-device entitlement.
    static bool runtimeAvailable();

    bool ensureBusOpen() override;
    void closeBus() override;
    bool isBusOpen() const override;
    bool pluginDevice(uint32_t serial, GamepadIdentity identity) override;
    bool supportsIdentity(GamepadIdentity identity) const override;
    const char* backendId() const override { return BACKEND_ID_MAC_HID; }
    bool unplugDevice(uint32_t serial) override;
    bool isDevicePlugged(uint32_t serial) const override;
    bool submitReport(uint32_t serial, const GamepadReport& report) override;
    void setRumbleCallback(RumbleCallback cb) override;
    void setLightbarCallback(const LightbarCallback& cb) override;

    // DS4 slots only: IMU rides the same input report (no separate sink to
    // fail), so motionBackendOk is true for plugged DS4 slots and, matching
    // the ViGEm adapter, false for plugged Xbox-typed slots.
    bool submitMotion(uint32_t serial, const MotionReport& report) override;
    bool supportsMotionForType(uint8_t controllerType) const override;
    bool motionBackendOk(uint32_t serial) const override;

    bool submitBattery(uint32_t serial, const BatteryReport& report) override;
    bool submitTouchpad(uint32_t serial, const TouchpadReport& report) override;

    // Protocol 5/7 desktop pointer, keyboard, and UTF-8 text injection via
    // Quartz CGEvent (gated on macOS Accessibility permission).
    bool submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) override;
    bool submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                               int wheelH) override;
    bool supportsRelativeMouse() const override;
    bool submitAbsolutePointer(uint16_t normX, uint16_t normY, const MouseButtons& buttons,
                               uint8_t flags, int wheelV = 0, int wheelH = 0) override;
    bool submitAbsolutePointerOnDisplay(uint32_t displayKey, uint16_t normX, uint16_t normY,
                                        const MouseButtons& buttons, uint8_t flags, int wheelV = 0,
                                        int wheelH = 0) override;
    bool supportsAbsolutePointer() const override;
    bool submitKeyboard(uint16_t hidUsage, uint16_t modifiers, uint8_t flags) override;
    void releaseAllKeys() override;
    bool submitText(std::string_view utf8) override;
    bool supportsKeyboard() const override;
    bool supportsTouchPen() const override { return false; }
    void refreshIdleInput() override;

#ifdef SATELLITE_BUILD_TESTS
    // Drives the output-report path synthetically (as if a game wrote report
    // 0x05), since firing the real kernel path needs an entitled host plus a
    // running game. Thread-safe; mirrors invokeLightbarForTest on Linux.
    void injectOutputReportForTest(uint32_t serial, const uint8_t* data, size_t len);

    // The liveness token the kernel blocks capture weakly; tests pin that it
    // expires with the adapter (a quarantined device's late block no-ops).
    std::weak_ptr<void> callbackHubForTest() const;

    // Marks a slot plugged without opening an IOHIDUserDevice so lock-free
    // hot-path submit tests exercise full report packing even on unentitled CI.
    void plugFakeSlotForTest(uint32_t serial, bool isDS4);
#endif

  private:
    struct Slot;
    struct SlotTable;       // fixed array of slots; IOKit members stay in the .cpp
    struct QuarantinedSlot; // pre-allocated node so closeBus quarantine never allocates
    struct CallbackHub;     // rumble/lightbar sinks + their mutex; blocks hold it weakly

    bool plugCommon(uint32_t serial, bool isDS4);
    static bool submitSlot(Slot& slot); // pack + HandleReport; lock-free on Receive
    void handleOutputReport(uint32_t serial, uint32_t reportId, const uint8_t* data, size_t len);

    struct DisplayBoundsCache {
        std::atomic<uint64_t> seq{0ULL};
        double originX = 0.0;
        double originY = 0.0;
        double width = 0.0;
        double height = 0.0;
        bool valid = false;
    };

    void refreshDisplayBounds() noexcept;
    bool readDisplayBounds(double& originX, double& originY, double& width,
                           double& height) const noexcept;
    bool cachedAccessibilityTrusted() const noexcept;
#ifdef __APPLE__
    static void onDisplayReconfigured(uint32_t display, uint32_t flags, void* userInfo) noexcept;
#endif

    mutable TrackedMutex mtx_{"machid.devices"};
    std::atomic<bool> busOpen_{false};
    std::unique_ptr<SlotTable> slots_;
    // Devices whose cancel never confirmed. Unreachable by any submit; their
    // kernel refs are never released (see the locking protocol). Linked through
    // pre-allocated QuarantinedSlot nodes so closeBus cannot throw.
    std::unique_ptr<QuarantinedSlot> quarantined_;
    std::shared_ptr<CallbackHub> hub_;
    std::atomic<uint32_t> prevMouseButtonsBits_{0U};
    std::array<std::atomic<bool>, 256> pressedKeys_{};
    mutable std::atomic<bool> accessibilityTrusted_{false};
    mutable std::atomic<int64_t> accessibilityCheckedMs_{0};
    mutable DisplayBoundsCache displayBounds_{};
    std::atomic<bool> cursorPosValid_{false};
    std::atomic<double> cursorX_{0.0};
    std::atomic<double> cursorY_{0.0};
    bool displayReconfigRegistered_ = false;
};
