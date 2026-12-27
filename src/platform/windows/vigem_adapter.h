// SPDX-License-Identifier: LGPL-3.0-or-later
// Hot path: per-serial state is a flat array (no hash lookups); each slot owns a
// persistent event + submit buffer so a submit is one memcpy. IO is synchronous
// (GetOverlappedResult TRUE): fire-and-forget was tried and the dish saw "no
// input reaching the game".
#pragma once

#include "core/gamepad_backend.h"
#include "core/ports.h"
#include "core/tracked_mutex.h"
#include "pointer_inject.h"

#include <winsock2.h>
#include <windows.h>
#include <setupapi.h>
#include "ViGEm/BusShared.h"

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>

class ViGEmAdapter : public IGamepadPort {
  public:
    ViGEmAdapter();
    ~ViGEmAdapter() override;

    bool ensureBusOpen() override;
    void closeBus() override;
    bool isBusOpen() const override;
    bool pluginDevice(uint32_t serial, GamepadIdentity identity) override;
    bool supportsIdentity(GamepadIdentity identity) const override;
    const char* backendId() const override { return BACKEND_ID_VIGEM; }
    bool unplugDevice(uint32_t serial) override;
    bool isDevicePlugged(uint32_t serial) const override;
    bool submitReport(uint32_t serial, const GamepadReport& report) override;
    void setRumbleCallback(RumbleCallback cb) override;
    void setLightbarCallback(const LightbarCallback& cb) override;

    bool submitMotion(uint32_t serial, const MotionReport& report) override;
    bool submitBattery(uint32_t serial, const BatteryReport& report) override;
    bool submitTouchpad(uint32_t serial, const TouchpadReport& report) override;
    bool submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) override;
    bool submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                               int wheelH) override;
    bool submitAbsolutePointer(uint16_t xNorm, uint16_t yNorm, const MouseButtons& buttons,
                               uint8_t flags, int wheelV = 0, int wheelH = 0) override;
    bool submitKeyboard(uint16_t hidUsage, uint16_t modifiers, uint8_t flags) override;
    void releaseAllKeys() override;
    bool submitText(const std::string& utf8) override;
    void refreshIdleInput() override { flushPointerInjectDiagnostic(); }
    bool supportsRelativeMouse() const override { return true; }
    bool supportsKeyboard() const override { return true; }
    bool supportsAbsolutePointer() const override { return true; }
    bool supportsMotionForType(uint8_t controllerType) const override;
    bool motionBackendOk(uint32_t serial) const override;

  private:
    struct NotificationWorker {
        std::thread th;
        HANDLE cancel = nullptr;
        bool isDS4 = false;
    };

    // Merges the latest gamepad/IMU/touchpad samples into one DS4_REPORT_EX.
    // Only meaningful when slot.isDS4.
    struct DS4State {
        DS4_REPORT_EX report{};
        std::chrono::steady_clock::time_point lastSubmit{};
        uint8_t touchPacket = 0;
        uint8_t trackingId0 = 0;
        uint8_t trackingId1 = 0;
        bool fingerDown0 = false;
        bool fingerDown1 = false;
        bool touchpadButton = false;
    };

    // Slot 0 unused (serial 0 = not plugged). Buffers persist across IOCTLs so a
    // submit is one memcpy.
    struct IoSlot {
        // Persistent to avoid a CreateEvent/CloseHandle pair on the 250 Hz hot path.
        HANDLE event = nullptr;

        // All three kept: a DS4 slot may fall back EX to basic mid-session when
        // an older driver rejects the EX IOCTL.
        XUSB_SUBMIT_REPORT xsr{};
        DS4_SUBMIT_REPORT ds4Basic{};
        DS4_SUBMIT_REPORT_EX ds4Ex{};

        DS4State ds4{}; // valid only when isDS4 && plugged

        // Lock-free per-serial latest-wins mailbox so Receive thread never blocks
        // on synchronous ViGEmBus DeviceIoControl calls.
        std::atomic<uint32_t> pendingSeq{0};
        std::atomic<bool> dirty{false};
        GamepadReport pendingXusb{};
        DS4_REPORT_EX pendingDs4{};
        bool pendingIsDs4 = false;

        std::atomic<bool> plugged{false};
        std::atomic<bool> isDS4{false};
        std::atomic<bool> exSupported{true};
    };

    std::atomic<HANDLE> busHandle_{INVALID_HANDLE_VALUE};
    mutable TrackedMutex busMtx_{"vigem.bus"};

    // Dedicated submit worker thread offloads synchronous DeviceIoControl calls
    // off the UDP Receive thread.
    HANDLE submitWakeEvent_ = nullptr;
    std::atomic<bool> submitStopping_{false};
    std::thread submitThread_;
    void ensureSubmitWorker();
    void stopSubmitWorker();
    void submitLoop();
    void enqueueXusbSubmit(IoSlot& slot, const GamepadReport& report) noexcept;
    void enqueueDs4Submit(IoSlot& slot) noexcept;

    // Slot 0 unused so indexing matches wire-level serial numbers.
    std::array<IoSlot, MAX_BACKEND_CONTROLLERS + 1> io_;

    // Plug/unplug-time only (not hot path), so a map is fine.
    std::unordered_map<uint32_t, NotificationWorker> notifWorkers_;

    RumbleCallback rumbleCb_;
    LightbarCallback lightbarCb_;
    std::atomic<uint64_t> cbGen_{1};

    RelMouseButtonState relMouseBtns_;
    InjectedKeyboardState injectedKbd_;

    void startNotificationWorker(uint32_t serial, bool isDS4); // caller holds busMtx_
    void stopNotificationWorker(uint32_t serial);              // caller holds busMtx_
    void notificationLoop(uint32_t serial, bool isDS4, HANDLE cancel);

    // On the first EX rejection (pre-1.17 ViGEmBus), latch exSupported off and
    // retry via basic DS4_REPORT so buttons/sticks still work.
    bool submitDS4(uint32_t serial, HANDLE bus);

    // Fold a gamepad frame into the DS4 slot's EX report and submit it.
    // submitReport routes DS4 serials here.
    bool submitDS4Report(uint32_t serial, HANDLE bus, const GamepadReport& report);
};
