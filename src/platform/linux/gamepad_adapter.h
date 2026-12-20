// SPDX-License-Identifier: LGPL-3.0-or-later
// Button codes/axis ranges follow the in-tree xpad and hid-sony evdev
// conventions so SDL2 and Steam Input recognize them as first-class controllers.
#pragma once

#include "core/gamepad_backend.h"
#include "core/ports.h"
#include "core/tracked_mutex.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

class GamepadAdapter : public IGamepadPort {
  public:
    GamepadAdapter() = default;
    // The battery and lightbar mirror writes under proxyDir instead of
    // /tmp/satellite; the tests pass a directory of their own.
    explicit GamepadAdapter(std::string proxyDir) : proxyDir_(std::move(proxyDir)) {}
    ~GamepadAdapter() override;

    bool ensureBusOpen() override;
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
    bool supportsRelativeMouse() const override { return true; }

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

        // kernel effect-id to magnitudes from the latest UI_FF_UPLOAD. EV_FF
        // value>0 plays at these; value==0 stops (re-emit zeros to the dish).
        struct EffectMags {
            uint16_t strong = 0;
            uint16_t weak = 0;
        };
        std::unordered_map<int, EffectMags> effects;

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
    int openMotionUinputDevice(uint32_t serial);
    int openTouchpadUinputDevice(uint32_t serial);
    int openRelMouseUinputDevice();

    void startReader(uint32_t serial, Device& dev);
    void stopReader(uint32_t serial, Device& dev);
    void readerLoop(uint32_t serial, int fd, int wakeFd);
    // readerLoop's three kernel requests.
    void onFfUpload(uint32_t serial, int fd, int requestId);
    void onFfErase(uint32_t serial, int fd, int requestId);
    void onFfPlay(uint32_t serial, int effectId, int playValue);

    // Switch Pro has a distinct evdev layout (Nintendo A/B + X/Y swap, ZL/ZR as
    // buttons).
    bool submitSwitch(int fd, const InputReport& input);

    mutable TrackedMutex mtx_{"uinput.devices"};
    std::atomic<bool> busOpen_{false};
    std::atomic<bool> hasPendingBattery_{false};
    Device devices_[MAX_BACKEND_CONTROLLERS + 1];

    // Copied under mtx_ before each call so the reader doesn't hold the lock
    // across the user-supplied callback.
    RumbleCallback rumbleCb_;

    LightbarCallback lightbarCb_;

    int relMouseFd_ = -1;
    MouseButtons relMouseBtns_;

    const std::string proxyDir_ = "/tmp/satellite";
};
