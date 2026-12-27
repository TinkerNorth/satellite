// SPDX-License-Identifier: LGPL-3.0-or-later
// IOKit shell for the macOS virtual-DS4 backend. All byte shaping lives in
// ds4_report.h (pure); this file owns IOHIDUserDevice lifecycles, the
// per-device dispatch queue, and the set/get-report plumbing. Locking
// protocol is documented in mac_hid_gamepad_adapter.h.
#include "mac_hid_gamepad_adapter.h"

#include "core/ds4_report.h"
#include "core/bits.h"
#include "core/checked_io.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <vector>

// SATELLITE_HAS_IOHIDUSERDEVICE comes from the header (shared with the test
// binaries); the stub branch below preserves the historical inert behavior
// when the SDK lacks the API.
#if SATELLITE_HAS_IOHIDUSERDEVICE

#if __has_include(<IOKit/hidsystem/IOHIDUserDevice.h>)
#include <IOKit/hidsystem/IOHIDUserDevice.h>
#else
#include <IOKit/hid/IOHIDUserDevice.h>
#endif

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>

namespace bits = satellite::bits;

namespace {

inline bool isValidSerial(uint32_t serial) {
    return serial >= 1 && serial <= MAX_BACKEND_CONTROLLERS;
}

void setDictNumber(CFMutableDictionaryRef dict, CFStringRef key, int32_t value) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
    if (n != nullptr) {
        CFDictionarySetValue(dict, key, n);
        CFRelease(n);
    }
}

void setDictString(CFMutableDictionaryRef dict, CFStringRef key, const char* value) {
    CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, value, kCFStringEncodingUTF8);
    if (s != nullptr) {
        CFDictionarySetValue(dict, key, s);
        CFRelease(s);
    }
}

// Minimal vendor-page descriptor for the entitlement probe. Deliberately NOT
// the DS4 descriptor: the probe device exists for a few milliseconds and a
// transient "DualShock 4" appearing in the HID system could confuse games or
// the OS gamepad UI; a vendor-defined usage is adopted by nothing.
const uint8_t kProbeDescriptor[] = {
    0x06, 0x00, 0xFF, // Usage Page (Vendor 0xFF00)
    0x09, 0x01,       // Usage (0x01)
    0xA1, 0x01,       // Collection (Application)
    0x15, 0x00,       //   Logical Minimum (0)
    0x26, 0xFF, 0x00, //   Logical Maximum (255)
    0x75, 0x08,       //   Report Size (8)
    0x95, 0x01,       //   Report Count (1)
    0x09, 0x01,       //   Usage (0x01)
    0x81, 0x02,       //   Input (Data,Var,Abs)
    0xC0,             // End Collection
};

// Attempt one minimal create. NULL means no entitlement (or HID stack
// refusal); the result is cached by runtimeAvailable() because entitlements
// cannot change within a process lifetime.
bool probeCreateOnce() {
    CFDataRef desc = CFDataCreate(kCFAllocatorDefault, kProbeDescriptor, sizeof(kProbeDescriptor));
    if (desc == nullptr) return false;
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (props == nullptr) {
        CFRelease(desc);
        return false;
    }
    CFDictionarySetValue(props, CFSTR(kIOHIDReportDescriptorKey), desc);
    setDictString(props, CFSTR(kIOHIDProductKey), "Satellite Capability Probe");

    IOHIDUserDeviceRef dev = IOHIDUserDeviceCreateWithProperties(kCFAllocatorDefault, props, 0);
    const bool ok = (dev != nullptr);
    // Never scheduled/activated, so a plain release is the documented teardown.
    if (dev != nullptr) CFRelease(dev);
    CFRelease(props);
    CFRelease(desc);
    return ok;
}

// Confirmed-teardown timeout. The cancel handler normally fires in
// microseconds; a miss means something is badly wrong and the caller must
// quarantine the serial instead of freeing a possibly-live device.
const int64_t kCancelTimeoutNs = 2LL * NSEC_PER_SEC;

} // namespace

// Pre-allocated node carried by a live slot so a cancel timeout in
// unplugDevice/closeBus can quarantine the handles without allocating.
struct MacHidGamepadAdapter::QuarantinedSlot {
    IOHIDUserDeviceRef device = nullptr;
    dispatch_queue_t queue = nullptr;
    dispatch_semaphore_t cancelled = nullptr;
    std::unique_ptr<QuarantinedSlot> next;
};

// All IOKit and pack state for one serial in the fixed SlotTable array.
// Lifecycle fields are written before plugged.store(true, release) and
// extracted after plugged.exchange(false, acq_rel); Receive owns pack state
// lock-free while plugged.
struct MacHidGamepadAdapter::Slot {
    std::atomic<bool> plugged{false};
    std::atomic<bool> isDS4{false};
    IOHIDUserDeviceRef device = nullptr;
    dispatch_queue_t queue = nullptr;         // serial queue for set/get blocks
    dispatch_semaphore_t cancelled = nullptr; // signalled by the cancel handler
    std::unique_ptr<QuarantinedSlot> quarantineNode;
    Ds4InputState state{};
    uint8_t touchPacketSeq = 0; // next touch frame counter (use-then-increment)
    std::chrono::steady_clock::time_point lastSubmit{};
    uint8_t buf[DS4V2_INPUT_REPORT_BYTES] = {};
#ifdef SATELLITE_BUILD_TESTS
    bool fakeForTest = false;
#endif
};

struct MacHidGamepadAdapter::SlotTable {
    std::array<Slot, MAX_BACKEND_CONTROLLERS + 1> items{};
};

// Everything a kernel set-report block may touch, shared so the block can
// capture it weakly (see the header's locking protocol): a quarantined
// device outlives the adapter, and its late blocks must no-op.
// Per-serial atomic generation cache eliminates per-report mutex locks on
// steady-state feedback dispatch (each serial runs on its own serial GCD queue).
struct MacHidGamepadAdapter::CallbackHub {
    struct SerialCache {
        uint64_t gen = 0U;
        RumbleCallback rumbleCb;
        LightbarCallback lightbarCb;
    };

    TrackedMutex mtx{"machid.callbacks"};
    std::atomic<uint64_t> gen{1U};
    RumbleCallback rumbleCb;
    LightbarCallback lightbarCb;
    std::array<SerialCache, MAX_BACKEND_CONTROLLERS + 1> perSerial{};

    void dispatchOutputReport(uint32_t serial, uint32_t reportId, const uint8_t* data, size_t len) {
        const Ds4OutputReport out = ds4ParseOutputReport(reportId, data, len);
        if (!out.valid) return;

        if (isValidSerial(serial)) {
            SerialCache& cache = perSerial[serial];
            const uint64_t curGen = gen.load(std::memory_order_acquire);
            if (cache.gen != curGen) {
                std::lock_guard<TrackedMutex> lk(mtx);
                cache.rumbleCb = rumbleCb;
                cache.lightbarCb = lightbarCb;
                cache.gen = gen.load(std::memory_order_acquire);
            }
            if (out.rumbleValid && cache.rumbleCb) {
                cache.rumbleCb(serial, ds4RumbleFromOutput(out));
            }
            if (out.lightbarValid && cache.lightbarCb) {
                cache.lightbarCb(serial, out.r, out.g, out.b);
            }
            return;
        }

        RumbleCallback rcb;
        LightbarCallback lcb;
        {
            std::lock_guard<TrackedMutex> lk(mtx);
            rcb = rumbleCb;
            lcb = lightbarCb;
        }
        if (out.rumbleValid && rcb) rcb(serial, ds4RumbleFromOutput(out));
        if (out.lightbarValid && lcb) lcb(serial, out.r, out.g, out.b);
    }
};

MacHidGamepadAdapter::MacHidGamepadAdapter()
    : slots_(std::make_unique<SlotTable>()), hub_(std::make_shared<CallbackHub>()) {}

MacHidGamepadAdapter::~MacHidGamepadAdapter() { closeBus(); }

bool MacHidGamepadAdapter::runtimeAvailable() {
    // -1 unknown, 0 unavailable, 1 available. The probe is attempted at most
    // once per process; probeBackend() runs per HTTP request and must stay
    // cheap and side-effect-free after the first call.
    static std::atomic<int> cached{-1};
    int v = cached.load(std::memory_order_acquire);
    if (v == -1) {
        v = probeCreateOnce() ? 1 : 0;
        cached.store(v, std::memory_order_release);
    }
    return v == 1;
}

bool MacHidGamepadAdapter::ensureBusOpen() {
    // The "bus" is the per-process ability to create IOHIDUserDevices;
    // individual devices are created per plugin, like uinput nodes.
    const bool available = runtimeAvailable();
    busOpen_.store(available, std::memory_order_release);
    return available;
}

void MacHidGamepadAdapter::closeBus() {
    // An unconfirmed teardown has no SessionService to quarantine it here
    // (the bus is going away), so the count is what is left to report.
    size_t unconfirmed = 0;
    for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; ++serial) {
        if (!slots_->items[serial].plugged.load(std::memory_order_acquire)) continue;
        if (!unplugDevice(serial)) unconfirmed++;
    }
    if (unconfirmed != 0) {
        satellite::io::stderrWritten(
            std::fprintf(stderr,
                         "satellite: bus closed with %zu virtual pad(s) whose teardown never "
                         "confirmed; their kernel devices are left in place\n",
                         unconfirmed));
    }

    busOpen_.store(false, std::memory_order_release);
}

bool MacHidGamepadAdapter::isBusOpen() const { return busOpen_.load(std::memory_order_acquire); }

namespace {

// The virtual pad's IOKit identity: the DS4 v2 descriptor and USB identity so
// macOS's DualShock support adopts it, a MAC-formatted serial string distinct
// per backend serial (as real hardware exposes), and the DS4's 250 Hz USB poll
// interval. nullptr when IOKit refuses.
IOHIDUserDeviceRef createDs4UserDevice(uint32_t serial) {
    CFDataRef desc = CFDataCreate(kCFAllocatorDefault, DS4V2_REPORT_DESCRIPTOR,
                                  static_cast<CFIndex>(DS4V2_REPORT_DESCRIPTOR_BYTES));
    if (desc == nullptr) return nullptr;
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (props == nullptr) {
        CFRelease(desc);
        return nullptr;
    }
    CFDictionarySetValue(props, CFSTR(kIOHIDReportDescriptorKey), desc);
    setDictNumber(props, CFSTR(kIOHIDVendorIDKey), DS4V2_VENDOR_ID);
    setDictNumber(props, CFSTR(kIOHIDProductIDKey), DS4V2_PRODUCT_ID);
    setDictNumber(props, CFSTR(kIOHIDVersionNumberKey), DS4V2_VERSION_BCD);
    setDictString(props, CFSTR(kIOHIDManufacturerKey), DS4V2_MANUFACTURER_STRING);
    setDictString(props, CFSTR(kIOHIDProductKey), DS4V2_PRODUCT_STRING);
    const std::string serialStr = ds4SerialString(serial);
    setDictString(props, CFSTR(kIOHIDSerialNumberKey), serialStr.c_str());
    setDictString(props, CFSTR(kIOHIDTransportKey), "USB");
    setDictNumber(props, CFSTR(kIOHIDCountryCodeKey), 0);
    setDictNumber(props, CFSTR(kIOHIDPrimaryUsagePageKey), kHIDPage_GenericDesktop);
    setDictNumber(props, CFSTR(kIOHIDPrimaryUsageKey), kHIDUsage_GD_GamePad);
    // 250 Hz, the DS4's USB poll interval, in microseconds.
    setDictNumber(props, CFSTR(kIOHIDReportIntervalKey), 4000);

    IOHIDUserDeviceRef dev = IOHIDUserDeviceCreateWithProperties(kCFAllocatorDefault, props, 0);
    CFRelease(props);
    CFRelease(desc);
    return dev;
}

// Feature-report reads (calibration / firmware / pairing) served from the pure
// blob table so DS4 drivers complete their adoption handshake.
IOReturn serveFeatureReport(uint32_t serial, IOHIDReportType type, uint32_t reportID,
                            uint8_t* report, CFIndex* reportLength) {
    if (type != kIOHIDReportTypeFeature || report == nullptr || reportLength == nullptr) {
        return kIOReturnUnsupported;
    }
    uint8_t blob[64];
    const size_t n = ds4FeatureReport(reportID, serial, blob);
    if (n == 0) return kIOReturnUnsupported;
    size_t copy = n;
    if (*reportLength >= 0 && static_cast<size_t>(*reportLength) < copy) {
        copy = static_cast<size_t>(*reportLength);
    }
    std::memcpy(report, blob, copy);
    *reportLength = static_cast<CFIndex>(copy);
    return kIOReturnSuccess;
}

} // namespace

bool MacHidGamepadAdapter::plugCommon(uint32_t serial, bool isDS4) {
    if (!isValidSerial(serial)) return false;

    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        if (!busOpen_.load(std::memory_order_acquire)) return false;
        if (slots_->items[serial].plugged.load(std::memory_order_relaxed)) return false;
    }

    IOHIDUserDeviceRef dev = createDs4UserDevice(serial);
    if (dev == nullptr) {
        satellite::io::stderrWritten(
            std::fprintf(stderr,
                         "satellite: IOHIDUserDevice create failed for serial=%u; "
                         "virtual pad unavailable\n",
                         serial));
        return false;
    }

    const std::string queueName = "com.tinkernorth.satellite.machid." + std::to_string(serial);
    dispatch_queue_t queue = dispatch_queue_create(queueName.c_str(), DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t cancelled = dispatch_semaphore_create(0);
    auto quarantineNode = std::make_unique<QuarantinedSlot>();
    if (queue == nullptr || cancelled == nullptr) {
        if (queue != nullptr) dispatch_release(queue);
        if (cancelled != nullptr) dispatch_release(cancelled);
        CFRelease(dev);
        return false;
    }

    // Both blocks are registered before activation per the IOHIDUserDevice
    // contract. Output reports (rumble + lightbar) from whatever game adopted
    // the pad go to the hub, which the block (copied by the API) captures
    // weakly, never `this`: on the cancel-timeout quarantine path the device
    // outlives the adapter, and a late invocation must degrade to a no-op.
    std::weak_ptr<CallbackHub> weakHub = hub_;
    IOHIDUserDeviceRegisterSetReportBlock(dev, ^IOReturn(IOHIDReportType type, uint32_t reportID,
                                                         const uint8_t* report,
                                                         CFIndex reportLength) {
      if (type != kIOHIDReportTypeOutput || report == nullptr || reportLength <= 0) {
          return kIOReturnUnsupported;
      }
      std::shared_ptr<CallbackHub> hub = weakHub.lock();
      if (hub == nullptr) return kIOReturnUnsupported;
      hub->dispatchOutputReport(serial, reportID, report, static_cast<size_t>(reportLength));
      return kIOReturnSuccess;
    });
    IOHIDUserDeviceRegisterGetReportBlock(dev, ^IOReturn(IOHIDReportType type, uint32_t reportID,
                                                         uint8_t* report, CFIndex* reportLength) {
      return serveFeatureReport(serial, type, reportID, report, reportLength);
    });

    IOHIDUserDeviceSetDispatchQueue(dev, queue);
    IOHIDUserDeviceSetCancelHandler(dev, ^{ dispatch_semaphore_signal(cancelled); });
    IOHIDUserDeviceActivate(dev);

    std::unique_lock<TrackedMutex> lk(mtx_);
    Slot& slot = slots_->items[serial];
    if (!busOpen_.load(std::memory_order_acquire) || slot.plugged.load(std::memory_order_relaxed)) {
        lk.unlock();
        IOHIDUserDeviceCancel(dev);
        const long rc =
            dispatch_semaphore_wait(cancelled, dispatch_time(DISPATCH_TIME_NOW, kCancelTimeoutNs));
        if (rc != 0) {
            quarantineNode->device = dev;
            quarantineNode->queue = queue;
            quarantineNode->cancelled = cancelled;
            std::lock_guard<TrackedMutex> qlk(mtx_);
            quarantineNode->next = std::move(quarantined_);
            quarantined_ = std::move(quarantineNode);
        } else {
            CFRelease(dev);
            dispatch_release(queue);
            dispatch_release(cancelled);
        }
        return false;
    }
    slot.device = dev;
    slot.queue = queue;
    slot.cancelled = cancelled;
    slot.quarantineNode = std::move(quarantineNode);
    slot.isDS4.store(isDS4, std::memory_order_relaxed);
    slot.state = Ds4InputState{};
    slot.touchPacketSeq = 0;
    slot.lastSubmit = {};

    // Prime with one neutral report (centred sticks, hat released, battery
    // wired-full) so the pad is not a stuck corner before the first frame,
    // mirroring the ViGEm plug-in centring. The pad is usable without it (the
    // first real frame lands the same way), so a refusal is reported, not
    // treated as a failed plug.
    if (!submitSlot(slot)) {
        satellite::io::stderrWritten(
            std::fprintf(stderr,
                         "satellite: IOHIDUserDevice refused the priming report for serial=%u; "
                         "the pad reads as idle only from its first real frame\n",
                         serial));
    }

    slot.plugged.store(true, std::memory_order_release);
    return true;
}

bool MacHidGamepadAdapter::pluginDevice(uint32_t serial, GamepadIdentity identity) {
    // macOS adopts no XUSB-shaped HID device, so an Xbox-typed slot publishes the
    // same DS4 hardware identity; isDS4 only gates motion/touch/battery routing.
    return plugCommon(serial, /*isDS4=*/identity != GamepadIdentity::Xbox);
}

bool MacHidGamepadAdapter::supportsIdentity(GamepadIdentity identity) const {
    // Entitled IOHIDUserDevice materializes Xbox (as DS4) and DS4. DualSense (own
    // report codec) and Switch Pro (subcommand handshake) are not yet wired here.
    return identity == GamepadIdentity::Xbox || identity == GamepadIdentity::DS4;
}

bool MacHidGamepadAdapter::unplugDevice(uint32_t serial) {
    if (!isValidSerial(serial)) return true; // nothing to remove

    IOHIDUserDeviceRef device = nullptr;
    dispatch_queue_t queue = nullptr;
    dispatch_semaphore_t cancelled = nullptr;
    std::unique_ptr<QuarantinedSlot> quarantineNode;
    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        Slot& slot = slots_->items[serial];
        if (!slot.plugged.exchange(false, std::memory_order_acq_rel)) {
            return true; // never plugged, already gone
        }
        device = slot.device;
        queue = slot.queue;
        cancelled = slot.cancelled;
        quarantineNode = std::move(slot.quarantineNode);
        slot.device = nullptr;
        slot.queue = nullptr;
        slot.cancelled = nullptr;
        slot.isDS4.store(false, std::memory_order_relaxed);
#ifdef SATELLITE_BUILD_TESTS
        slot.fakeForTest = false;
#endif
    }

    if (device == nullptr) return true;

    // Cancel + wait OUTSIDE mtx_ (an in-flight set-report block may be
    // contending for hub_->mtx; holding mtx_ across wait is unnecessary).
    IOHIDUserDeviceCancel(device);
    const long rc =
        dispatch_semaphore_wait(cancelled, dispatch_time(DISPATCH_TIME_NOW, kCancelTimeoutNs));
    if (rc != 0) {
        // Unconfirmed teardown: the refs are never released (freeing them
        // under a possibly-live callback risks a use-after-free), and failure
        // is reported so SessionService quarantines the serial. The
        // pre-allocated node keeps closeBus noexcept.
        satellite::io::stderrWritten(
            std::fprintf(stderr,
                         "satellite: IOHIDUserDevice cancel timed out for serial=%u; "
                         "serial will be quarantined\n",
                         serial));
        quarantineNode->device = device;
        quarantineNode->queue = queue;
        quarantineNode->cancelled = cancelled;
        std::lock_guard<TrackedMutex> lk(mtx_);
        quarantineNode->next = std::move(quarantined_);
        quarantined_ = std::move(quarantineNode);
        return false;
    }
    CFRelease(device);
    dispatch_release(queue);
    dispatch_release(cancelled);
    return true;
}

bool MacHidGamepadAdapter::isDevicePlugged(uint32_t serial) const {
    return isValidSerial(serial) && slots_->items[serial].plugged.load(std::memory_order_acquire);
}

// Advances the free-running DS4 timestamp exactly like the Windows adapter
// (~5.33 us/unit, 16/3), packs the current state, and hands the report to the
// kernel. The 6-bit frame counter advances per packed report, as real hardware
// does per USB frame. Lock-free on Receive.
bool MacHidGamepadAdapter::submitSlot(Slot& slot) {
#ifdef SATELLITE_BUILD_TESTS
    if (slot.device == nullptr && !slot.fakeForTest) return false;
#else
    if (slot.device == nullptr) return false;
#endif
    const auto now = std::chrono::steady_clock::now();
    if (slot.lastSubmit.time_since_epoch().count() != 0) {
        const auto us =
            std::chrono::duration_cast<std::chrono::microseconds>(now - slot.lastSubmit).count();
        slot.state.timestamp = static_cast<uint16_t>(slot.state.timestamp + (us * 3) / 16);
    }
    slot.lastSubmit = now;

    ds4PackInputReport(slot.state, slot.buf);
    slot.state.frameCounter = bits::lowByte((bits::u32(slot.state.frameCounter) + 1U) & 0x3FU);

#ifdef SATELLITE_BUILD_TESTS
    if (slot.fakeForTest && slot.device == nullptr) return true;
#endif
    const IOReturn ret = IOHIDUserDeviceHandleReportWithTimeStamp(
        slot.device, mach_absolute_time(), slot.buf, DS4V2_INPUT_REPORT_BYTES);
    return ret == kIOReturnSuccess;
}

bool MacHidGamepadAdapter::submitReport(uint32_t serial, const GamepadReport& report) {
    if (!isValidSerial(serial)) return false;
    Slot& slot = slots_->items[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return false;
    slot.state.pad = report;
    return submitSlot(slot);
}

bool MacHidGamepadAdapter::submitMotion(uint32_t serial, const MotionReport& report) {
    if (!isValidSerial(serial)) return false;
    Slot& slot = slots_->items[serial];
    if (!slot.plugged.load(std::memory_order_acquire) ||
        !slot.isDS4.load(std::memory_order_relaxed)) {
        return false;
    }
    // Wire scale == DS4 raw scale; the calibration feature report makes
    // consumer scaling the identity (see ds4_report.h).
    slot.state.motion = report;
    return submitSlot(slot);
}

bool MacHidGamepadAdapter::supportsMotionForType(uint8_t controllerType) const {
    // Backend-shape, not per-serial: the motion-capable supported types route
    // motion, matching the ViGEm and uinput adapters. (Unobservable unentitled:
    // callers gate on ctrl.active, which needs an open bus that never opens
    // without the entitlement.)
    return supportsIdentity(controllerIdentity(controllerType)) &&
           controllerTypeHasMotion(controllerType);
}

bool MacHidGamepadAdapter::motionBackendOk(uint32_t serial) const {
    // Unknown serial (unplug/query race) reads true so the web UI never shows
    // a phantom "broken backend" badge; plugged Xbox-typed slots have no IMU
    // surface (parity with ViGEm); plugged DS4 slots always do, because the
    // IMU rides the one input report rather than a separate sink.
    if (!isValidSerial(serial)) return true;
    const Slot& slot = slots_->items[serial];
    if (!slot.plugged.load(std::memory_order_acquire)) return true;
    return slot.isDS4.load(std::memory_order_relaxed);
}

bool MacHidGamepadAdapter::submitBattery(uint32_t serial, const BatteryReport& report) {
    if (!isValidSerial(serial)) return false;
    Slot& slot = slots_->items[serial];
    if (!slot.plugged.load(std::memory_order_acquire) ||
        !slot.isDS4.load(std::memory_order_relaxed)) {
        return false;
    }
    slot.state.batteryByte = ds4BatteryByte(report);
    return submitSlot(slot);
}

bool MacHidGamepadAdapter::submitTouchpad(uint32_t serial, const TouchpadReport& report) {
    if (!isValidSerial(serial)) return false;
    Slot& slot = slots_->items[serial];
    if (!slot.plugged.load(std::memory_order_acquire) ||
        !slot.isDS4.load(std::memory_order_relaxed)) {
        return false;
    }
    Ds4InputState& st = slot.state;

    // Fresh tracking id on each up->down transition so consumers read a new
    // contact rather than a teleporting drag (same policy as ViGEm/uinput).
    if (report.finger0.active && !st.finger0.active) {
        st.touchTrackingId0 = bits::lowByte((bits::u32(st.touchTrackingId0) + 1U) & 0x7FU);
    }
    if (report.finger1.active && !st.finger1.active) {
        st.touchTrackingId1 = bits::lowByte((bits::u32(st.touchTrackingId1) + 1U) & 0x7FU);
    }
    st.finger0 = report.finger0;
    st.finger1 = report.finger1;
    st.touchpadButtonPressed = report.buttonPressed;
    // Use-then-increment: the packed frame keeps this counter value until the
    // next touch sample, so plain gamepad frames re-send the same touch frame
    // and consumers correctly treat it as stale.
    st.touchPacketCounter = slot.touchPacketSeq++;
    return submitSlot(slot);
}

void MacHidGamepadAdapter::setRumbleCallback(RumbleCallback cb) {
    std::lock_guard<TrackedMutex> lk(hub_->mtx);
    hub_->rumbleCb = std::move(cb);
    hub_->gen.fetch_add(1U, std::memory_order_release);
}

void MacHidGamepadAdapter::setLightbarCallback(const LightbarCallback& cb) {
    std::lock_guard<TrackedMutex> lk(hub_->mtx);
    hub_->lightbarCb = cb;
    hub_->gen.fetch_add(1U, std::memory_order_release);
}

void MacHidGamepadAdapter::handleOutputReport(uint32_t serial, uint32_t reportId,
                                              const uint8_t* data, size_t len) {
    hub_->dispatchOutputReport(serial, reportId, data, len);
}

#ifdef SATELLITE_BUILD_TESTS
void MacHidGamepadAdapter::injectOutputReportForTest(uint32_t serial, const uint8_t* data,
                                                     size_t len) {
    handleOutputReport(serial, DS4V2_OUTPUT_REPORT_ID, data, len);
}

std::weak_ptr<void> MacHidGamepadAdapter::callbackHubForTest() const { return hub_; }

void MacHidGamepadAdapter::plugFakeSlotForTest(uint32_t serial, bool isDS4) {
    if (!isValidSerial(serial)) return;
    std::lock_guard<TrackedMutex> lk(mtx_);
    Slot& slot = slots_->items[serial];
    slot.device = nullptr;
    slot.fakeForTest = true;
    slot.isDS4.store(isDS4, std::memory_order_relaxed);
    slot.state = Ds4InputState{};
    slot.touchPacketSeq = 0;
    slot.lastSubmit = {};
    slot.plugged.store(true, std::memory_order_release);
}
#endif

#else // !SATELLITE_HAS_IOHIDUSERDEVICE

// SDK without IOHIDUserDevice: behavior-identical to the historical macOS
// stub. The bus reports unavailable and plug-in/submit are refused;
// SessionService still runs end-to-end and clients learn no controllers can
// attach via the backendUnavailable apply result.

struct MacHidGamepadAdapter::Slot {};
struct MacHidGamepadAdapter::SlotTable {};
struct MacHidGamepadAdapter::QuarantinedSlot {};
struct MacHidGamepadAdapter::CallbackHub {};

MacHidGamepadAdapter::MacHidGamepadAdapter() = default;
MacHidGamepadAdapter::~MacHidGamepadAdapter() = default;

bool MacHidGamepadAdapter::runtimeAvailable() { return false; }
bool MacHidGamepadAdapter::ensureBusOpen() { return false; }
void MacHidGamepadAdapter::closeBus() {}
bool MacHidGamepadAdapter::isBusOpen() const { return false; }
bool MacHidGamepadAdapter::plugCommon(uint32_t, bool) { return false; }
bool MacHidGamepadAdapter::pluginDevice(uint32_t, GamepadIdentity) { return false; }
bool MacHidGamepadAdapter::supportsIdentity(GamepadIdentity) const { return false; }
bool MacHidGamepadAdapter::unplugDevice(uint32_t) { return true; } // nothing existed to remove
bool MacHidGamepadAdapter::isDevicePlugged(uint32_t) const { return false; }
bool MacHidGamepadAdapter::submitSlot(Slot&) { return false; }
bool MacHidGamepadAdapter::submitReport(uint32_t, const GamepadReport&) { return false; }
bool MacHidGamepadAdapter::submitMotion(uint32_t, const MotionReport&) { return false; }
bool MacHidGamepadAdapter::supportsMotionForType(uint8_t) const { return false; }
bool MacHidGamepadAdapter::motionBackendOk(uint32_t) const { return true; }
bool MacHidGamepadAdapter::submitBattery(uint32_t, const BatteryReport&) { return false; }
bool MacHidGamepadAdapter::submitTouchpad(uint32_t, const TouchpadReport&) { return false; }
void MacHidGamepadAdapter::setRumbleCallback(RumbleCallback) {}
void MacHidGamepadAdapter::setLightbarCallback(const LightbarCallback&) {}
void MacHidGamepadAdapter::handleOutputReport(uint32_t, uint32_t, const uint8_t*, size_t) {}

#ifdef SATELLITE_BUILD_TESTS
void MacHidGamepadAdapter::injectOutputReportForTest(uint32_t, const uint8_t*, size_t) {}
std::weak_ptr<void> MacHidGamepadAdapter::callbackHubForTest() const { return {}; }
void MacHidGamepadAdapter::plugFakeSlotForTest(uint32_t, bool) {}
#endif

#endif // SATELLITE_HAS_IOHIDUSERDEVICE
