// SPDX-License-Identifier: LGPL-3.0-or-later
#include "vigem_adapter.h"

#include "core/ds4_report.h"
#include "core/touchpad_codec.h"
#include "pointer_inject.h"
#include "vigem.h"
#include "core/bits.h"

namespace bits = satellite::bits;

extern HANDLE openVigemBus();
extern bool pluginTarget(HANDLE bus, unsigned long serial);
extern bool pluginTargetDS4(HANDLE bus, unsigned long serial);
extern bool unplugTarget(HANDLE bus, unsigned long serial);
extern bool waitNextXusbNotification(HANDLE bus, unsigned long serial, HANDLE cancel,
                                     XUSB_REQUEST_NOTIFICATION& out);
extern bool waitNextDS4Notification(HANDLE bus, unsigned long serial, HANDLE cancel,
                                    DS4_REQUEST_NOTIFICATION& out);

namespace {

inline bool isValidSerial(uint32_t serial) {
    return serial >= 1 && serial <= MAX_BACKEND_CONTROLLERS;
}

} // namespace

ViGEmAdapter::ViGEmAdapter() = default;

ViGEmAdapter::~ViGEmAdapter() { closeBus(); }

void ViGEmAdapter::ensureSubmitWorker() {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    if (submitThread_.joinable()) return;
    if (submitWakeEvent_ == nullptr) {
        submitWakeEvent_ =
            CreateEventW(nullptr, /*manualReset=*/FALSE, /*initialState=*/FALSE, nullptr);
    }
    submitStopping_.store(false, std::memory_order_release);
    submitThread_ = std::thread([this] { submitLoop(); });
}

void ViGEmAdapter::stopSubmitWorker() {
    submitStopping_.store(true, std::memory_order_release);
    if (submitWakeEvent_ != nullptr) SetEvent(submitWakeEvent_);
    if (submitThread_.joinable()) {
        blockingRegion("thread.join");
        submitThread_.join();
    }
    if (submitWakeEvent_ != nullptr) {
        CloseHandle(submitWakeEvent_);
        submitWakeEvent_ = nullptr;
    }
}

void ViGEmAdapter::enqueueXusbSubmit(IoSlot& slot, const GamepadReport& report) noexcept {
    const uint32_t seq = slot.pendingSeq.load(std::memory_order_relaxed);
    slot.pendingSeq.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.pendingXusb = report;
    slot.pendingIsDs4 = false;
    slot.pendingSeq.store(seq + 2U, std::memory_order_release);
    slot.dirty.store(true, std::memory_order_release);
    if (submitWakeEvent_ != nullptr) SetEvent(submitWakeEvent_);
}

void ViGEmAdapter::enqueueDs4Submit(IoSlot& slot) noexcept {
    const uint32_t seq = slot.pendingSeq.load(std::memory_order_relaxed);
    slot.pendingSeq.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.pendingDs4 = slot.ds4.report;
    slot.pendingIsDs4 = true;
    slot.pendingSeq.store(seq + 2U, std::memory_order_release);
    slot.dirty.store(true, std::memory_order_release);
    if (submitWakeEvent_ != nullptr) SetEvent(submitWakeEvent_);
}

void ViGEmAdapter::submitLoop() {
    ScopedThreadRole role(ThreadRole::BackendWorker);
    while (!submitStopping_.load(std::memory_order_acquire)) {
        bool didWork = false;
        const HANDLE bus = busHandle_.load(std::memory_order_acquire);
        if (bus != INVALID_HANDLE_VALUE) {
            for (uint32_t s = 1; s <= MAX_BACKEND_CONTROLLERS; ++s) {
                IoSlot& slot = io_[s];
                if (!slot.dirty.exchange(false, std::memory_order_acq_rel)) continue;
                if (!slot.plugged.load(std::memory_order_acquire) || slot.event == nullptr) {
                    continue;
                }
                didWork = true;
                GamepadReport xusbCopy{};
                DS4_REPORT_EX ds4Copy{};
                bool isDs4Copy = false;
                bool stable = false;
                for (int attempt = 0; attempt < 16; ++attempt) {
                    const uint32_t before = slot.pendingSeq.load(std::memory_order_acquire);
                    if ((before & 1U) != 0U) {
                        std::this_thread::yield();
                        continue;
                    }
                    isDs4Copy = slot.pendingIsDs4;
                    if (isDs4Copy) {
                        ds4Copy = slot.pendingDs4;
                    } else {
                        xusbCopy = slot.pendingXusb;
                    }
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (slot.pendingSeq.load(std::memory_order_relaxed) == before) {
                        stable = true;
                        break;
                    }
                }
                if (!stable) {
                    slot.dirty.store(true, std::memory_order_release);
                    continue;
                }
                if (!isDs4Copy) {
                    static_assert(sizeof(GamepadReport) == sizeof(XUSB_REPORT),
                                  "GamepadReport and XUSB_REPORT must match");
                    (void)submitXusbSync(bus, static_cast<unsigned long>(s), slot.xsr, slot.event,
                                         &xusbCopy);
                } else {
                    if (slot.exSupported.load(std::memory_order_relaxed)) {
                        if (submitDs4ExSync(bus, static_cast<unsigned long>(s), slot.ds4Ex,
                                            slot.event, ds4Copy)) {
                            continue;
                        }
                        slot.exSupported.store(false, std::memory_order_relaxed);
                    }
                    DS4_REPORT basic;
                    DS4_REPORT_INIT(&basic);
                    basic.bThumbLX = ds4Copy.Report.bThumbLX;
                    basic.bThumbLY = ds4Copy.Report.bThumbLY;
                    basic.bThumbRX = ds4Copy.Report.bThumbRX;
                    basic.bThumbRY = ds4Copy.Report.bThumbRY;
                    basic.wButtons = ds4Copy.Report.wButtons;
                    basic.bSpecial = ds4Copy.Report.bSpecial;
                    basic.bTriggerL = ds4Copy.Report.bTriggerL;
                    basic.bTriggerR = ds4Copy.Report.bTriggerR;
                    (void)submitDs4Sync(bus, static_cast<unsigned long>(s), slot.ds4Basic,
                                        slot.event, basic);
                }
            }
        }
        if (didWork) continue;
        if (submitWakeEvent_ != nullptr) {
            WaitForSingleObject(submitWakeEvent_, 50U);
        } else {
            Sleep(1U);
        }
    }
}

bool ViGEmAdapter::ensureBusOpen() {
    if (busHandle_.load(std::memory_order_acquire) != INVALID_HANDLE_VALUE) return true;
    blockingRegion("vigem.pnp");
    const HANDLE bus = openVigemBus();
    if (bus == INVALID_HANDLE_VALUE) return false;
    busHandle_.store(bus, std::memory_order_release);
    ensureSubmitWorker();
    return true;
}

void ViGEmAdapter::closeBus() {
    // Stop submit worker first so no DeviceIoControl is in flight on slot.event.
    stopSubmitWorker();

    // Stop notification workers next: they hold pending IOCTLs on busHandle_.
    // Closing the bus (which the destructor does) allocates nothing: stopping a
    // worker drops busMtx_ to join it, so each pass stops the first one left.
    for (;;) {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        if (notifWorkers_.empty()) break;
        stopNotificationWorker(notifWorkers_.begin()->first);
    }

    std::lock_guard<TrackedMutex> lk(busMtx_);

    // Sync submits have all completed, so no IOCTL is in flight; safe to free
    // each slot's persistent event.
    for (uint32_t s = 1; s <= MAX_BACKEND_CONTROLLERS; s++) {
        IoSlot& slot = io_[s];
        slot.plugged.store(false, std::memory_order_release);
        if (slot.event != nullptr) {
            CloseHandle(slot.event);
            slot.event = nullptr;
        }
        slot.isDS4.store(false, std::memory_order_relaxed);
        slot.ds4 = {};
    }

    const HANDLE bus = busHandle_.exchange(INVALID_HANDLE_VALUE, std::memory_order_acq_rel);
    if (bus != INVALID_HANDLE_VALUE) CloseHandle(bus);
}

bool ViGEmAdapter::isBusOpen() const {
    return busHandle_.load(std::memory_order_acquire) != INVALID_HANDLE_VALUE;
}

// Per-serial OVERLAPPED hEvent for the slot's sync submits. Created signalled
// so no teardown path can ever block on it; submit state is otherwise immaterial.
static HANDLE makeSlotEvent() {
    return CreateEventW(nullptr, /*manualReset=*/FALSE, /*initialState=*/TRUE, nullptr);
}

bool ViGEmAdapter::pluginDevice(uint32_t serial, GamepadIdentity identity) {
    if (!isValidSerial(serial)) return false;
    const bool isDS4 = identity == GamepadIdentity::DS4;
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);
    if (bus == INVALID_HANDLE_VALUE) return false;

    const auto tgt = static_cast<unsigned long>(serial);
    blockingRegion("vigem.pnp");
    const bool ok = isDS4 ? pluginTargetDS4(bus, tgt) : pluginTarget(bus, tgt);
    if (!ok) return false;

    IoSlot& slot = io_[serial];
    if (slot.event == nullptr) slot.event = makeSlotEvent();
    slot.isDS4.store(isDS4, std::memory_order_relaxed);
    slot.exSupported.store(true, std::memory_order_relaxed);
    slot.ds4 = {};

    if (isDS4) {
        // Centre the sticks (0x80) so the pad isn't a stuck corner pre-first-frame.
        slot.ds4.report.Report.bThumbLX = 0x80;
        slot.ds4.report.Report.bThumbLY = 0x80;
        slot.ds4.report.Report.bThumbRX = 0x80;
        slot.ds4.report.Report.bThumbRY = 0x80;
        slot.ds4.report.Report.bBatteryLvl = 0x1B; // cable connected + fully charged
    }

    // Probe the EX path now so motionBackendOk(serial) reflects real IMU-sink
    // capability by the time the controller-add ACK is built (submitDS4
    // latches exSupported off if this ViGEmBus is too old). Best-effort.
    if (isDS4) submitDS4(serial, bus);

    std::lock_guard<TrackedMutex> lk(busMtx_);
    slot.plugged.store(true, std::memory_order_release);
    startNotificationWorker(serial, isDS4);
    return true;
}

// ViGEmBus materializes only Xbox360Wired + DualShock4Wired targets; DualSense
// and SwitchPro are impossible on this backend.
bool ViGEmAdapter::supportsIdentity(GamepadIdentity identity) const {
    return identity == GamepadIdentity::Xbox || identity == GamepadIdentity::DS4;
}

bool ViGEmAdapter::unplugDevice(uint32_t serial) {
    if (!isValidSerial(serial)) return true; // nothing to remove

    // Stop the worker first; explicit cancel keeps the unplug path deterministic.
    {
        std::lock_guard<TrackedMutex> lk(busMtx_);
        stopNotificationWorker(serial);
    }

    IoSlot& slot = io_[serial];
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);

    // A closed bus has no live targets; the device is gone by definition.
    if (bus == INVALID_HANDLE_VALUE) {
        slot.plugged.store(false, std::memory_order_release);
        slot.isDS4.store(false, std::memory_order_relaxed);
        slot.ds4 = {};
        return true;
    }

    // Stop accepting submissions before unplug so a receiver can't race it.
    slot.plugged.store(false, std::memory_order_release);
    slot.dirty.store(false, std::memory_order_release);

    // Sync submits mean nothing holds slot.xsr/event now, so no drain wait.
    blockingRegion("vigem.pnp");
    const bool ok = unplugTarget(bus, static_cast<unsigned long>(serial));

    // Keep slot.event for a possible replug; final close is in closeBus.
    slot.isDS4.store(false, std::memory_order_relaxed);
    slot.ds4 = {};
    return ok;
}

bool ViGEmAdapter::isDevicePlugged(uint32_t serial) const {
    if (!isValidSerial(serial)) return false;
    if (busHandle_.load(std::memory_order_acquire) == INVALID_HANDLE_VALUE) return false;
    return io_[serial].plugged.load(std::memory_order_acquire);
}

bool ViGEmAdapter::submitReport(uint32_t serial, const GamepadReport& report) {
    if (!isValidSerial(serial)) return false;
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);
    if (bus == INVALID_HANDLE_VALUE) return false;
    IoSlot& slot = io_[serial];
    if (!slot.plugged.load(std::memory_order_acquire) || slot.event == nullptr) return false;
    if (slot.isDS4.load(std::memory_order_relaxed)) return submitDS4Report(serial, bus, report);

    // Offload synchronous ViGEmBus DeviceIoControl off Receive onto submitThread_.
    enqueueXusbSubmit(slot, report);
    return true;
}

// ViGEm's DS4 report is the DualShock 4 report the core packs for every DS4
// shell, so the one button layout serves here too. These hold ViGEm's names to
// that layout: if the bus header ever moved a bit, this would fail to compile
// rather than mis-map a button.
static_assert(sonyBitFor(0x4000) == DS4_BUTTON_SQUARE && sonyBitFor(0x1000) == DS4_BUTTON_CROSS &&
                  sonyBitFor(0x2000) == DS4_BUTTON_CIRCLE &&
                  sonyBitFor(0x8000) == DS4_BUTTON_TRIANGLE,
              "face buttons: XUSB X/A/B/Y are the DS4's Square/Cross/Circle/Triangle");
static_assert(sonyBitFor(0x0100) == DS4_BUTTON_SHOULDER_LEFT &&
                  sonyBitFor(0x0200) == DS4_BUTTON_SHOULDER_RIGHT &&
                  sonyBitFor(0x0020) == DS4_BUTTON_SHARE &&
                  sonyBitFor(0x0010) == DS4_BUTTON_OPTIONS &&
                  sonyBitFor(0x0040) == DS4_BUTTON_THUMB_LEFT &&
                  sonyBitFor(0x0080) == DS4_BUTTON_THUMB_RIGHT,
              "shoulders, menu pair and thumb clicks: XUSB bits are the DS4's");
static_assert(SONY_BUTTON_L2 == DS4_BUTTON_TRIGGER_LEFT &&
                  SONY_BUTTON_R2 == DS4_BUTTON_TRIGGER_RIGHT,
              "the digital trigger bits sit where ViGEm expects them");
static_assert(ds4HatFromButtons(0x0001) == DS4_BUTTON_DPAD_NORTH &&
                  ds4HatFromButtons(0x0009) == DS4_BUTTON_DPAD_NORTHEAST &&
                  ds4HatFromButtons(0x0008) == DS4_BUTTON_DPAD_EAST &&
                  ds4HatFromButtons(0x000A) == DS4_BUTTON_DPAD_SOUTHEAST &&
                  ds4HatFromButtons(0x0002) == DS4_BUTTON_DPAD_SOUTH &&
                  ds4HatFromButtons(0x0006) == DS4_BUTTON_DPAD_SOUTHWEST &&
                  ds4HatFromButtons(0x0004) == DS4_BUTTON_DPAD_WEST &&
                  ds4HatFromButtons(0x0005) == DS4_BUTTON_DPAD_NORTHWEST &&
                  ds4HatFromButtons(0x0000) == DS4_BUTTON_DPAD_NONE,
              "the hat nibble is ViGEm's DS4_DPAD_DIRECTIONS");

// Folds `report` into the DS4 slot's running EX report and
// submits it so any cached gyro/accel/touch rides along.
bool ViGEmAdapter::submitDS4Report(uint32_t serial, HANDLE bus, const GamepadReport& report) {
    IoSlot& slot = io_[serial];

    // The EX report's leading fields are DS4_REPORT-identical.
    auto& er = slot.ds4.report.Report;
    er.bThumbLX = ds4StickByte(report.sThumbLX);
    er.bThumbLY = ds4StickByteInverted(report.sThumbLY);
    er.bThumbRX = ds4StickByte(report.sThumbRX);
    er.bThumbRY = ds4StickByteInverted(report.sThumbRY);
    // The hat and the buttons as the one Sony layout has them. No digital L2/R2
    // here: the bus synthesizes those from the analog triggers.
    er.wButtons = sonyButtonsFromXusb(report.wButtons, 0, 0);
    // Guide -> PS (bSpecial bit 0). Bit 1 is the touchpad click, owned by the
    // touchpad path, so it is carried over rather than cleared.
    const uint32_t ps = bits::anySet(report.wButtons, 0x0400U) ? 0x01U : 0x00U;
    er.bSpecial = bits::lowByte(ps | (slot.ds4.touchpadButton ? 0x02U : 0x00U));
    er.bTriggerL = report.bLeftTrigger;
    er.bTriggerR = report.bRightTrigger;
    if (slot.exSupported.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::steady_clock::now();
        if (slot.ds4.lastSubmit.time_since_epoch().count() != 0) {
            const auto us =
                std::chrono::duration_cast<std::chrono::microseconds>(now - slot.ds4.lastSubmit)
                    .count();
            er.wTimestamp = static_cast<USHORT>(er.wTimestamp + (us * 3) / 16);
        }
        slot.ds4.lastSubmit = now;
    }
    enqueueDs4Submit(slot);
    (void)bus;
    return true;
}

bool ViGEmAdapter::submitMotion(uint32_t serial, const MotionReport& report) {
    if (!isValidSerial(serial)) return false;
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);
    if (bus == INVALID_HANDLE_VALUE) return false;

    IoSlot& slot = io_[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return false;
    if (!slot.isDS4.load(std::memory_order_relaxed)) return false;

    auto& er = slot.ds4.report.Report;
    er.wGyroX = report.gyroX;
    er.wGyroY = report.gyroY;
    er.wGyroZ = report.gyroZ;
    er.wAccelX = report.accelX;
    er.wAccelY = report.accelY;
    er.wAccelZ = report.accelZ;

    enqueueDs4Submit(slot);
    // IMU fields only reach the host on the EX path
    return slot.exSupported.load(std::memory_order_relaxed);
}

bool ViGEmAdapter::submitBattery(uint32_t serial, const BatteryReport& report) {
    if (!isValidSerial(serial)) return false;
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);
    if (bus == INVALID_HANDLE_VALUE) return false;

    IoSlot& slot = io_[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return false;
    if (!slot.isDS4.load(std::memory_order_relaxed)) return false;

    slot.ds4.report.Report.bBatteryLvl = ds4BatteryByte(report);
    enqueueDs4Submit(slot);
    return slot.exSupported.load(std::memory_order_relaxed);
}

bool ViGEmAdapter::submitTouchpad(uint32_t serial, const TouchpadReport& report) {
    if (!isValidSerial(serial)) return false;
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);
    if (bus == INVALID_HANDLE_VALUE) return false;

    IoSlot& slot = io_[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return false;
    if (!slot.isDS4.load(std::memory_order_relaxed)) return false;
    DS4State& st = slot.ds4;
    auto& er = st.report.Report;

    // Bump tracking id on up->down so a consumer reads a new contact, not a
    // teleporting drag.
    if (report.finger0.active && !st.fingerDown0) {
        st.trackingId0 = bits::lowByte((bits::u32(st.trackingId0) + 1U) & 0x7FU);
    }
    if (report.finger1.active && !st.fingerDown1) {
        st.trackingId1 = bits::lowByte((bits::u32(st.trackingId1) + 1U) & 0x7FU);
    }
    st.fingerDown0 = report.finger0.active;
    st.fingerDown1 = report.finger1.active;

    DS4_TOUCH& touch = er.sCurrentTouch;
    touch.bPacketCounter = st.touchPacket++;
    const auto f0 = ds4PackTouchFinger(report.finger0, st.trackingId0);
    const auto f1 = ds4PackTouchFinger(report.finger1, st.trackingId1);
    touch.bIsUpTrackingNum1 = f0[0];
    touch.bTouchData1[0] = f0[1];
    touch.bTouchData1[1] = f0[2];
    touch.bTouchData1[2] = f0[3];
    touch.bIsUpTrackingNum2 = f1[0];
    touch.bTouchData2[0] = f1[1];
    touch.bTouchData2[1] = f1[2];
    touch.bTouchData2[2] = f1[3];
    er.bTouchPacketsN = 1;

    // Trackpad click is bSpecial bit 1 (bit 0 = PS button). Cache it so
    // submitReport can re-apply it on plain gamepad frames.
    st.touchpadButton = report.buttonPressed;
    if (report.buttonPressed) {
        er.bSpecial |= 0x02U;
    } else {
        er.bSpecial = bits::lowByte(bits::u32(er.bSpecial) & ~0x02U);
    }

    enqueueDs4Submit(slot);
    return slot.exSupported.load(std::memory_order_relaxed);
}

bool ViGEmAdapter::submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) {
    return injectRelativeMouse(relMouseBtns_, dx, dy, buttons, wheelV);
}

bool ViGEmAdapter::submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                                         int wheelH) {
    return injectRelativeMouseEx(relMouseBtns_, dx, dy, buttons, wheelV, wheelH);
}

bool ViGEmAdapter::submitAbsolutePointer(uint16_t xNorm, uint16_t yNorm,
                                         const MouseButtons& buttons, uint8_t flags, int wheelV,
                                         int wheelH) {
    return injectAbsolutePointer(relMouseBtns_, xNorm, yNorm, buttons, flags, wheelV, wheelH);
}

bool ViGEmAdapter::submitKeyboard(uint16_t hidUsage, uint16_t /*modifiers*/, uint8_t flags) {
    return injectKeyboard(injectedKbd_, hidUsage, flags);
}

void ViGEmAdapter::releaseAllKeys() { releaseAllInjectedKeys(injectedKbd_); }

bool ViGEmAdapter::submitText(const std::string& utf8) { return injectUnicodeText(utf8); }

bool ViGEmAdapter::supportsMotionForType(uint8_t controllerType) const {
    return supportsIdentity(controllerIdentity(controllerType)) &&
           controllerTypeHasMotion(controllerType);
}

// Motion rides only the DS4 EX report, so true requires a plugged DS4 slot whose
// EX submit was accepted. X360 has no IMU surface; unplugged/unknown reads true
// (false would surface a phantom "broken backend" badge).
bool ViGEmAdapter::motionBackendOk(uint32_t serial) const {
    if (!isValidSerial(serial)) return true;
    const IoSlot& slot = io_[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return true;
    if (!slot.isDS4.load(std::memory_order_relaxed)) return false;
    return slot.exSupported.load(std::memory_order_relaxed);
}

bool ViGEmAdapter::submitDS4(uint32_t serial, HANDLE bus) {
    IoSlot& slot = io_[serial];
    if (slot.event == nullptr) return false;
    DS4State& st = slot.ds4;

    if (slot.exSupported.load(std::memory_order_relaxed)) {
        // Advance the free-running DS4 timestamp (~5.33 us/unit, 16/3). Skipped
        // on the first submit.
        const auto now = std::chrono::steady_clock::now();
        if (st.lastSubmit.time_since_epoch().count() != 0) {
            const auto us =
                std::chrono::duration_cast<std::chrono::microseconds>(now - st.lastSubmit).count();
            st.report.Report.wTimestamp =
                static_cast<USHORT>(st.report.Report.wTimestamp + (us * 3) / 16);
        }
        st.lastSubmit = now;

        if (submitDs4ExSync(bus, (unsigned long)serial, slot.ds4Ex, slot.event, st.report)) {
            return true;
        }
        // EX rejected (ViGEmBus < 1.17): latch EX off and fall through to basic
        // so buttons/sticks keep working (no IMU). The sync submit makes this
        // observable; fire-and-forget returns success on ERROR_IO_PENDING, so
        // the rejection would be missed and PlayStation input would die here.
        slot.exSupported.store(false, std::memory_order_relaxed);
    }

    DS4_REPORT basic;
    DS4_REPORT_INIT(&basic);
    basic.bThumbLX = st.report.Report.bThumbLX;
    basic.bThumbLY = st.report.Report.bThumbLY;
    basic.bThumbRX = st.report.Report.bThumbRX;
    basic.bThumbRY = st.report.Report.bThumbRY;
    basic.wButtons = st.report.Report.wButtons;
    basic.bSpecial = st.report.Report.bSpecial;
    basic.bTriggerL = st.report.Report.bTriggerL;
    basic.bTriggerR = st.report.Report.bTriggerR;
    return submitDs4Sync(bus, (unsigned long)serial, slot.ds4Basic, slot.event, basic);
}

void ViGEmAdapter::setRumbleCallback(RumbleCallback cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    rumbleCb_ = std::move(cb);
    cbGen_.fetch_add(1, std::memory_order_release);
}

void ViGEmAdapter::setLightbarCallback(const LightbarCallback& cb) {
    std::lock_guard<TrackedMutex> lk(busMtx_);
    lightbarCb_ = cb;
    cbGen_.fetch_add(1, std::memory_order_release);
}

// Caller holds busMtx_.
void ViGEmAdapter::startNotificationWorker(uint32_t serial, bool isDS4) {
    auto& w = notifWorkers_[serial];
    w.cancel = CreateEvent(nullptr, TRUE /* manual reset */, FALSE, nullptr);
    w.isDS4 = isDS4;
    HANDLE cancelHandle = w.cancel;
    w.th = std::thread(
        [this, serial, isDS4, cancelHandle] { notificationLoop(serial, isDS4, cancelHandle); });
}

// Caller holds busMtx_.
void ViGEmAdapter::stopNotificationWorker(uint32_t serial) {
    auto it = notifWorkers_.find(serial);
    if (it == notifWorkers_.end()) return;
    NotificationWorker w = std::move(it->second);
    notifWorkers_.erase(it);
    if (w.cancel != nullptr) SetEvent(w.cancel);
    // Drop + reacquire busMtx_ around the join so the worker's own lock
    // acquisition (for the rumble callback copy) doesn't deadlock.
    busMtx_.unlock();
    blockingRegion("thread.join");
    if (w.th.joinable()) w.th.join();
    if (w.cancel != nullptr) CloseHandle(w.cancel);
    busMtx_.lock();
}

void ViGEmAdapter::notificationLoop(uint32_t serial, bool isDS4, HANDLE cancel) {
    ScopedThreadRole role(ThreadRole::BackendWorker);
    const HANDLE bus = busHandle_.load(std::memory_order_acquire);
    if (bus == INVALID_HANDLE_VALUE) return;

    RumbleCallback cachedRumble;
    LightbarCallback cachedLightbar;
    uint64_t cachedGen = 0;
    const auto refreshCallbacks = [&] {
        const uint64_t gen = cbGen_.load(std::memory_order_acquire);
        if (gen == cachedGen) return;
        std::lock_guard<TrackedMutex> lk(busMtx_);
        cachedRumble = rumbleCb_;
        cachedLightbar = lightbarCb_;
        cachedGen = cbGen_.load(std::memory_order_acquire);
    };
    refreshCallbacks();

    while (true) {
        if (isDS4) {
            DS4_REQUEST_NOTIFICATION n{};
            if (!waitNextDS4Notification(bus, (unsigned long)serial, cancel, n)) return;
            RumbleReport rr{};
            rr.strongMagnitude = static_cast<uint16_t>(n.LargeMotor) * 257;
            rr.weakMagnitude = static_cast<uint16_t>(n.SmallMotor) * 257;
            refreshCallbacks();
            if (cachedRumble) cachedRumble(serial, rr);
            if (cachedLightbar) {
                cachedLightbar(serial, n.LightbarColor.Red, n.LightbarColor.Green,
                               n.LightbarColor.Blue);
            }
        } else {
            XUSB_REQUEST_NOTIFICATION n{};
            if (!waitNextXusbNotification(bus, (unsigned long)serial, cancel, n)) return;
            RumbleReport rr{};
            rr.strongMagnitude = static_cast<uint16_t>(n.LargeMotor) * 257;
            rr.weakMagnitude = static_cast<uint16_t>(n.SmallMotor) * 257;
            refreshCallbacks();
            if (cachedRumble) cachedRumble(serial, rr);
        }
    }
}
