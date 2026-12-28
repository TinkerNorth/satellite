// SPDX-License-Identifier: LGPL-3.0-or-later
// Button codes/axis ranges follow the in-tree xpad and hid-sony evdev
// conventions so SDL2 and Steam Input recognize them as first-class controllers.
#pragma once

#include "core/gamepad_backend.h"
#include "core/ports.h"
#include "core/tracked_mutex.h"

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

class GamepadAdapter : public IGamepadPort {
  public:
    GamepadAdapter() = default;
    // The battery and lightbar mirror writes under proxyDir instead of
    // /tmp/satellite; the tests pass a directory of their own.
    explicit GamepadAdapter(std::string proxyDir) : proxyDir_(std::move(proxyDir)) {}
    ~GamepadAdapter() override;

    bool ensureBusOpen() override;
    // Opens the host-global virtual pointer/keyboard uinput nodes independently
    // of whether any virtual gamepad is plugged (zero-controller desktop/GameStream).
    void ensureInputDevicesOpen();
    void closeBus() override;
    bool isBusOpen() const override;
    bool pluginDevice(uint32_t serial, GamepadIdentity identity) override;
    bool supportsIdentity(GamepadIdentity identity) const override;
    const char* backendId() const override { return BACKEND_ID_UINPUT; }
    bool unplugDevice(uint32_t serial) override;
    bool isDevicePlugged(uint32_t serial) const override;
    bool submitReport(uint32_t serial, const GamepadReport& report) override;
    bool submitInput(uint32_t serial, const InputReport& input) override;
    void setRumbleCallback(RumbleCallback cb) override;

    // DS4 only; Xbox pads and devices whose motion node failed to open return
    // false. SessionService still caches the sample for the web UI.
    bool submitMotion(uint32_t serial, const MotionReport& report) override;

    // Backend-shape query (not per-serial): only the DS4 profile has a motion node.
    bool supportsMotionForType(uint8_t controllerType) const override;

    // True iff this serial's motion node was created at plug-in time, to
    // distinguish a kernel-rejected backend from "no game subscribed".
    bool motionBackendOk(uint32_t serial) const override;

    // DS4 only. Xbox pads and DS4s whose touch node failed to open return false.
    bool submitTouchpad(uint32_t serial, const TouchpadReport& report) override;

    // Button level is tracked so a held click fires one press/one release.
    bool submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) override;
    bool submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                               int wheelH) override;
    bool submitAbsolutePointer(uint16_t xNorm, uint16_t yNorm, const MouseButtons& buttons,
                               uint8_t flags, int wheelV = 0, int wheelH = 0) override;
    bool submitAbsolutePointerOnDisplay(uint32_t displayKey, uint16_t xNorm, uint16_t yNorm,
                                        const MouseButtons& buttons, uint8_t flags, int wheelV = 0,
                                        int wheelH = 0) override;
    bool submitKeyboard(uint16_t hidUsage, uint16_t modifiers, uint8_t flags) override;
    void releaseAllKeys() override;
    bool supportsRelativeMouse() const override { return true; }
    bool supportsKeyboard() const override { return true; }
    bool supportsAbsolutePointer() const override { return true; }

    // uinput has no battery ioctl, so queue the latest sample lock-free on the
    // receive thread and mirror changes to /tmp/satellite/controller<serial>/battery
    // on the maintenance tick (refreshIdleInput).
    bool submitBattery(uint32_t serial, const BatteryReport& report) override;
    void refreshIdleInput() override;
    bool flushPendingBattery();

    // uinput has no RGB readback (EV_LED is single-bit), so this rarely fires.
    // The wrapper mirrors any fired colour to the sysfs-proxy lightbar file;
    // wiring matches the Windows ViGEm path for a future bridge.
    void setLightbarCallback(const LightbarCallback& cb) override;

#ifdef SATELLITE_BUILD_TESTS
    // Drives the lightbar callback synthetically since uinput has no RGB readback
    // to fire it from a real game. Thread-safe.
    void invokeLightbarForTest(uint32_t serial, uint8_t r, uint8_t g, uint8_t b);
#endif

    // Writes <base>/controller<serial>/<leaf>.
    static bool writeSysfsProxyFile(const std::string& base, uint32_t serial, const char* leaf,
                                    const std::string& contents);

  private:
    struct Device {
        std::atomic<bool> plugged{false};
        std::atomic<bool> motionOk{false};
        int fd = -1;
        int motionFd = -1; // motion-capable types only; -1 for Xbox or on open failure
        GamepadIdentity identity = GamepadIdentity::Xbox;
        std::thread readerThread;
        std::atomic<bool> readerRunning{false};
        // One-byte write wakes the reader's poll() at unplug.
        int wakePipeRead = -1;
        int wakePipeWrite = -1;

        // Fixed 16-entry effect table matching usetup.ff_effects_max = 16
        // (zero heap allocations on UI_FF_UPLOAD / UI_FF_ERASE / EV_FF).
        struct EffectEntry {
            bool active = false;
            int id = -1;
            uint16_t strong = 0;
            uint16_t weak = 0;
        };
        static constexpr size_t MAX_FF_EFFECTS = 16;
        std::array<EffectEntry, MAX_FF_EFFECTS> effects{};

        // Fresh touchTrackingId per touch-down so consumers see discrete
        // contacts; touchSlotId holds the live id per slot (-1 = lifted).
        int touchFd = -1;
        int32_t touchTrackingId = 0;
        int32_t touchSlotId[2] = {-1, -1};

        // Atomic mailbox written by Receive (submitBattery) and drained lazily
        // by Maintenance (refreshIdleInput): bit 31 = pending/written marker,
        // bits 8..15 = status, bits 0..7 = level. `lastWrittenBattery` is 0
        // until written or after unplug, preventing races with unplugDevice().
        std::atomic<uint32_t> pendingBattery{0};
        std::atomic<uint32_t> lastWrittenBattery{0};
    };

    int openUinputDevice(uint32_t serial, GamepadIdentity identity);
    int openMotionUinputDevice(uint32_t serial, GamepadIdentity identity);
    int openTouchpadUinputDevice(uint32_t serial, GamepadIdentity identity);
    int openRelMouseUinputDevice();
    int openAbsMouseUinputDevice();
    int openKeyboardUinputDevice();

    void startReader(uint32_t serial, Device& dev);
    void stopReader(uint32_t serial, Device& dev);
    void readerLoop(uint32_t serial, int fd, int wakeFd);
    // readerLoop's three kernel requests.
    void onFfUpload(uint32_t serial, int fd, int requestId);
    void onFfErase(uint32_t serial, int fd, int requestId);
    void onFfPlay(uint32_t serial, int effectId, int playValue, RumbleCallback& cachedCb,
                  uint64_t& cachedGen);

    // Switch Pro has a distinct evdev layout (Nintendo A/B + X/Y swap, ZL/ZR as
    // buttons).
    bool submitSwitch(int fd, const InputReport& input);

    mutable TrackedMutex mtx_{"uinput.devices"};
    std::atomic<bool> busOpen_{false};
    std::atomic<bool> hasPendingBattery_{false};
    Device devices_[MAX_BACKEND_CONTROLLERS + 1];

    // Cached per reader thread via atomic generation so steady-state EV_FF
    // rumble notifications acquire zero locks.
    RumbleCallback rumbleCb_;
    std::atomic<uint64_t> rumbleCbGen_{1};

    LightbarCallback lightbarCb_;

    std::atomic<int> relMouseFd_{-1};
    std::atomic<int> absMouseFd_{-1};
    std::atomic<int> keyboardFd_{-1};
    std::atomic<uint32_t> relMouseBtnsBits_{0U};
    std::atomic<uint32_t> absMouseBtnsBits_{0U};
    std::array<std::atomic<bool>, 256> pressedHidKeys_{};

    const std::string proxyDir_ = "/tmp/satellite";
};
