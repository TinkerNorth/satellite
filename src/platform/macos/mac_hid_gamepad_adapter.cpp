// SPDX-License-Identifier: LGPL-3.0-or-later
// IOKit shell for the macOS virtual-DS4 backend. All byte shaping lives in
// ds4_report.h (pure); this file owns IOHIDUserDevice lifecycles, the
// per-device dispatch queue, and the set/get-report plumbing. Locking
// protocol is documented in mac_hid_gamepad_adapter.h.
#include "mac_hid_gamepad_adapter.h"

#include "core/ds4_report.h"
#include "core/bits.h"
#include "core/checked_io.h"
#include "core/hid_key_map.h"
#include "core/screen/display_rect_mailbox.h"

#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>
#endif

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

#ifdef __APPLE__
void MacHidGamepadAdapter::onDisplayReconfigured(uint32_t /*display*/, uint32_t /*flags*/,
                                                 void* userInfo) noexcept {
    auto* self = static_cast<MacHidGamepadAdapter*>(userInfo);
    if (self != nullptr) self->refreshDisplayBounds();
}
#endif

MacHidGamepadAdapter::MacHidGamepadAdapter()
    : slots_(std::make_unique<SlotTable>()), hub_(std::make_shared<CallbackHub>()) {
#ifdef __APPLE__
    refreshDisplayBounds();
    if (CGDisplayRegisterReconfigurationCallback(&MacHidGamepadAdapter::onDisplayReconfigured,
                                                 this) == kCGErrorSuccess) {
        displayReconfigRegistered_ = true;
    }
#endif
}

MacHidGamepadAdapter::~MacHidGamepadAdapter() {
#ifdef __APPLE__
    if (displayReconfigRegistered_) {
        (void)CGDisplayRemoveReconfigurationCallback(&MacHidGamepadAdapter::onDisplayReconfigured,
                                                     this);
        displayReconfigRegistered_ = false;
    }
#endif
    closeBus();
}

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

#ifdef __APPLE__
namespace {

int64_t steadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint32_t packMouseButtons(const MouseButtons& b) noexcept {
    return (b.left ? 1U : 0U) | (b.right ? 2U : 0U) | (b.middle ? 4U : 0U) | (b.back ? 8U : 0U) |
           (b.forward ? 16U : 0U);
}

MouseButtons unpackMouseButtons(uint32_t bits) noexcept {
    MouseButtons b;
    b.left = (bits & 1U) != 0U;
    b.right = (bits & 2U) != 0U;
    b.middle = (bits & 4U) != 0U;
    b.back = (bits & 8U) != 0U;
    b.forward = (bits & 16U) != 0U;
    return b;
}

CGPoint queryCurrentCursorPoint() noexcept {
    CGEventRef ev = CGEventCreate(nullptr);
    if (ev == nullptr) return CGPointMake(0.0, 0.0);
    const CGPoint pt = CGEventGetLocation(ev);
    CFRelease(ev);
    return pt;
}

void postMouseButtonEvent(CGEventType type, CGMouseButton button, int64_t buttonNumber,
                          CGPoint pt) noexcept {
    CGEventRef ev = CGEventCreateMouseEvent(nullptr, type, pt, button);
    if (ev == nullptr) return;
    if (button == kCGMouseButtonCenter && buttonNumber >= 2) {
        CGEventSetIntegerValueField(ev, kCGMouseEventButtonNumber, buttonNumber);
    }
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

void postMouseButtonDiff(std::atomic<uint32_t>& prevBits, const MouseButtons& next,
                         CGPoint pt) noexcept {
    const uint32_t nextPacked = packMouseButtons(next);
    const uint32_t prevPacked = prevBits.exchange(nextPacked, std::memory_order_acq_rel);
    if (prevPacked == nextPacked) return;
    const MouseButtons prev = unpackMouseButtons(prevPacked);
    if (next.left != prev.left) {
        postMouseButtonEvent(next.left ? kCGEventLeftMouseDown : kCGEventLeftMouseUp,
                             kCGMouseButtonLeft, 0, pt);
    }
    if (next.right != prev.right) {
        postMouseButtonEvent(next.right ? kCGEventRightMouseDown : kCGEventRightMouseUp,
                             kCGMouseButtonRight, 1, pt);
    }
    if (next.middle != prev.middle) {
        postMouseButtonEvent(next.middle ? kCGEventOtherMouseDown : kCGEventOtherMouseUp,
                             kCGMouseButtonCenter, 2, pt);
    }
    if (next.back != prev.back) {
        postMouseButtonEvent(next.back ? kCGEventOtherMouseDown : kCGEventOtherMouseUp,
                             kCGMouseButtonCenter, 3, pt);
    }
    if (next.forward != prev.forward) {
        postMouseButtonEvent(next.forward ? kCGEventOtherMouseDown : kCGEventOtherMouseUp,
                             kCGMouseButtonCenter, 4, pt);
    }
}

void postScrollWheel(int wheelV, int wheelH) noexcept {
    if (wheelV == 0 && wheelH == 0) return;
    // Scale 120-per-notch wheel ticks to smooth pixel scroll units (1 notch ~= 24 px)
    // while keeping non-zero ticks responsive for micro-scroll gestures.
    auto toPixels = [](int delta) -> int32_t {
        if (delta == 0) return 0;
        const int scaled = delta / 5;
        if (scaled != 0) return static_cast<int32_t>(scaled);
        return delta > 0 ? 1 : -1;
    };
    const int32_t dy = toPixels(wheelV);
    const int32_t dx = -toPixels(wheelH); // CGEvent horizontal wheel: +left, -right
    CGEventRef ev = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, dy, dx);
    if (ev != nullptr) {
        CGEventPost(kCGHIDEventTap, ev);
        CFRelease(ev);
    }
}

CGEventFlags hidModifiersToCgFlags(uint8_t modifiers) noexcept {
    CGEventFlags flags = 0;
    if ((modifiers & 0x11U) != 0U) flags |= kCGEventFlagMaskControl;
    if ((modifiers & 0x22U) != 0U) flags |= kCGEventFlagMaskShift;
    if ((modifiers & 0x44U) != 0U) flags |= kCGEventFlagMaskAlternate;
    if ((modifiers & 0x88U) != 0U) flags |= kCGEventFlagMaskCommand;
    return flags;
}

} // namespace

void MacHidGamepadAdapter::refreshDisplayBounds() noexcept {
    const CGRect bounds = CGDisplayBounds(CGMainDisplayID());
    const uint64_t seq = displayBounds_.seq.load(std::memory_order_relaxed);
    displayBounds_.seq.store(seq + 1ULL, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    displayBounds_.originX = bounds.origin.x;
    displayBounds_.originY = bounds.origin.y;
    displayBounds_.width = bounds.size.width;
    displayBounds_.height = bounds.size.height;
    displayBounds_.valid = (bounds.size.width > 0.0 && bounds.size.height > 0.0);
    displayBounds_.seq.store(seq + 2ULL, std::memory_order_release);
    cursorPosValid_.store(false, std::memory_order_release);
}

bool MacHidGamepadAdapter::readDisplayBounds(double& originX, double& originY, double& width,
                                             double& height) const noexcept {
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t s1 = displayBounds_.seq.load(std::memory_order_acquire);
        if ((s1 & 1ULL) != 0ULL) continue;
        const double ox = displayBounds_.originX;
        const double oy = displayBounds_.originY;
        const double w = displayBounds_.width;
        const double h = displayBounds_.height;
        const bool ok = displayBounds_.valid;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (displayBounds_.seq.load(std::memory_order_relaxed) == s1) {
            originX = ox;
            originY = oy;
            width = w;
            height = h;
            return ok;
        }
    }
    return false;
}

bool MacHidGamepadAdapter::cachedAccessibilityTrusted() const noexcept {
    constexpr int64_t REFRESH_MS = 1000;
    const int64_t now = steadyNowMs();
    const int64_t prev = accessibilityCheckedMs_.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < REFRESH_MS) {
        return accessibilityTrusted_.load(std::memory_order_acquire);
    }
    const bool trusted = AXIsProcessTrusted() != 0;
    accessibilityTrusted_.store(trusted, std::memory_order_release);
    accessibilityCheckedMs_.store(now, std::memory_order_relaxed);
    return trusted;
}

void MacHidGamepadAdapter::refreshIdleInput() {
    const bool trusted = AXIsProcessTrusted() != 0;
    accessibilityTrusted_.store(trusted, std::memory_order_release);
    accessibilityCheckedMs_.store(steadyNowMs(), std::memory_order_relaxed);
}

bool MacHidGamepadAdapter::supportsRelativeMouse() const { return cachedAccessibilityTrusted(); }
bool MacHidGamepadAdapter::supportsAbsolutePointer() const { return cachedAccessibilityTrusted(); }
bool MacHidGamepadAdapter::supportsKeyboard() const { return cachedAccessibilityTrusted(); }

bool MacHidGamepadAdapter::submitRelativeMouse(int dx, int dy, const MouseButtons& buttons,
                                               int wheelV) {
    return submitRelativeMouseEx(dx, dy, buttons, wheelV, 0);
}

bool MacHidGamepadAdapter::submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons,
                                                 int wheelV, int wheelH) {
    if (!cachedAccessibilityTrusted()) return false;
    CGPoint pt{};
    if (cursorPosValid_.load(std::memory_order_acquire)) {
        pt.x = cursorX_.load(std::memory_order_relaxed);
        pt.y = cursorY_.load(std::memory_order_relaxed);
    } else {
        pt = queryCurrentCursorPoint();
        cursorX_.store(pt.x, std::memory_order_relaxed);
        cursorY_.store(pt.y, std::memory_order_relaxed);
        cursorPosValid_.store(true, std::memory_order_release);
    }
    if (dx != 0 || dy != 0) {
        pt.x += static_cast<double>(dx);
        pt.y += static_cast<double>(dy);
        double ox = 0.0;
        double oy = 0.0;
        double w = 0.0;
        double h = 0.0;
        if (readDisplayBounds(ox, oy, w, h)) {
            const double maxX = ox + w - 1.0;
            const double maxY = oy + h - 1.0;
            if (pt.x < ox) pt.x = ox;
            if (pt.x > maxX) pt.x = maxX;
            if (pt.y < oy) pt.y = oy;
            if (pt.y > maxY) pt.y = maxY;
        }
        cursorX_.store(pt.x, std::memory_order_relaxed);
        cursorY_.store(pt.y, std::memory_order_relaxed);

        CGEventType moveType = kCGEventMouseMoved;
        CGMouseButton dragBtn = kCGMouseButtonLeft;
        int64_t dragNum = 0;
        if (buttons.left) {
            moveType = kCGEventLeftMouseDragged;
        } else if (buttons.right) {
            moveType = kCGEventRightMouseDragged;
            dragBtn = kCGMouseButtonRight;
            dragNum = 1;
        } else if (buttons.middle || buttons.back || buttons.forward) {
            moveType = kCGEventOtherMouseDragged;
            dragBtn = kCGMouseButtonCenter;
            dragNum = buttons.middle ? 2 : (buttons.back ? 3 : 4);
        }
        CGEventRef moveEv = CGEventCreateMouseEvent(nullptr, moveType, pt, dragBtn);
        if (moveEv != nullptr) {
            CGEventSetIntegerValueField(moveEv, kCGMouseEventDeltaX, dx);
            CGEventSetIntegerValueField(moveEv, kCGMouseEventDeltaY, dy);
            if (moveType == kCGEventOtherMouseDragged) {
                CGEventSetIntegerValueField(moveEv, kCGMouseEventButtonNumber, dragNum);
            }
            CGEventPost(kCGHIDEventTap, moveEv);
            CFRelease(moveEv);
        }
    }
    postMouseButtonDiff(prevMouseButtonsBits_, buttons, pt);
    postScrollWheel(wheelV, wheelH);
    return true;
}

bool MacHidGamepadAdapter::submitAbsolutePointerOnDisplay(uint32_t displayKey, uint16_t normX,
                                                          uint16_t normY,
                                                          const MouseButtons& buttons,
                                                          uint8_t flags, int wheelV, int wheelH) {
    if (!cachedAccessibilityTrusted()) return false;
    satellite::screen::DisplayTopologySnapshot snap{};
    if (displayKey != 0U && satellite::screen::globalDisplayRectTable().read(snap) &&
        snap.count > 0U) {
        if (const auto* entry = satellite::screen::findDisplayRect(snap, displayKey)) {
            CGPoint pt{};
            if ((flags & POINTER_ABS_FLAG_HAS_MOVE) != 0U) {
                const auto px = satellite::screen::projectNormToDisplayPixel(*entry, normX, normY);
                pt.x = static_cast<double>(px.x);
                pt.y = static_cast<double>(px.y);
                cursorX_.store(pt.x, std::memory_order_relaxed);
                cursorY_.store(pt.y, std::memory_order_relaxed);
                cursorPosValid_.store(true, std::memory_order_release);
                CGEventType moveType = kCGEventMouseMoved;
                CGMouseButton dragBtn = kCGMouseButtonLeft;
                if (buttons.left) {
                    moveType = kCGEventLeftMouseDragged;
                } else if (buttons.right) {
                    moveType = kCGEventRightMouseDragged;
                    dragBtn = kCGMouseButtonRight;
                }
                CGEventRef moveEv = CGEventCreateMouseEvent(nullptr, moveType, pt, dragBtn);
                if (moveEv != nullptr) {
                    CGEventPost(kCGHIDEventTap, moveEv);
                    CFRelease(moveEv);
                }
            } else if (cursorPosValid_.load(std::memory_order_acquire)) {
                pt.x = cursorX_.load(std::memory_order_relaxed);
                pt.y = cursorY_.load(std::memory_order_relaxed);
            } else {
                pt = queryCurrentCursorPoint();
            }
            if ((flags & POINTER_ABS_FLAG_HAS_BUTTONS) != 0U) {
                postMouseButtonDiff(prevMouseButtonsBits_, buttons, pt);
            }
            if ((flags & POINTER_ABS_FLAG_HAS_SCROLL) != 0U) { postScrollWheel(wheelV, wheelH); }
            return true;
        }
    }
    return submitAbsolutePointer(normX, normY, buttons, flags, wheelV, wheelH);
}

bool MacHidGamepadAdapter::submitAbsolutePointer(uint16_t normX, uint16_t normY,
                                                 const MouseButtons& buttons, uint8_t flags,
                                                 int wheelV, int wheelH) {
    if (!cachedAccessibilityTrusted()) return false;
    double ox = 0.0;
    double oy = 0.0;
    double w = 0.0;
    double h = 0.0;
    const bool haveBounds = readDisplayBounds(ox, oy, w, h);
    CGPoint pt{};
    if (cursorPosValid_.load(std::memory_order_acquire)) {
        pt.x = cursorX_.load(std::memory_order_relaxed);
        pt.y = cursorY_.load(std::memory_order_relaxed);
    } else {
        pt = queryCurrentCursorPoint();
    }
    if ((flags & POINTER_ABS_FLAG_HAS_MOVE) != 0U && haveBounds) {
        pt.x = ox + (static_cast<double>(normX) / 65535.0) * (w - 1.0);
        pt.y = oy + (static_cast<double>(normY) / 65535.0) * (h - 1.0);
        cursorX_.store(pt.x, std::memory_order_relaxed);
        cursorY_.store(pt.y, std::memory_order_relaxed);
        cursorPosValid_.store(true, std::memory_order_release);
        CGEventType moveType = kCGEventMouseMoved;
        CGMouseButton dragBtn = kCGMouseButtonLeft;
        if (buttons.left) {
            moveType = kCGEventLeftMouseDragged;
        } else if (buttons.right) {
            moveType = kCGEventRightMouseDragged;
            dragBtn = kCGMouseButtonRight;
        }
        CGEventRef moveEv = CGEventCreateMouseEvent(nullptr, moveType, pt, dragBtn);
        if (moveEv != nullptr) {
            CGEventPost(kCGHIDEventTap, moveEv);
            CFRelease(moveEv);
        }
    }
    if ((flags & POINTER_ABS_FLAG_HAS_BUTTONS) != 0U) {
        postMouseButtonDiff(prevMouseButtonsBits_, buttons, pt);
    }
    if ((flags & POINTER_ABS_FLAG_HAS_SCROLL) != 0U) { postScrollWheel(wheelV, wheelH); }
    return true;
}

bool MacHidGamepadAdapter::submitKeyboard(uint16_t hidUsage, uint16_t modifiers, uint8_t flags) {
    if ((flags & KEYBOARD_FLAG_RELEASE_ALL) != 0U) {
        releaseAllKeys();
        return true;
    }
    if (!cachedAccessibilityTrusted()) return false;
    const int32_t keyCode = satellite::hidUsageToMacKeyCode(hidUsage);
    if (keyCode < 0) return false;
    const bool keyDown = (flags & KEYBOARD_FLAG_DOWN) != 0U;
    CGEventRef ev = CGEventCreateKeyboardEvent(nullptr, static_cast<CGKeyCode>(keyCode), keyDown);
    if (ev == nullptr) return false;
    const CGEventFlags cgFlags = hidModifiersToCgFlags(static_cast<uint8_t>(modifiers & 0xFFU));
    if (cgFlags != 0) CGEventSetFlags(ev, cgFlags);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
    if (hidUsage < pressedKeys_.size()) {
        pressedKeys_[hidUsage].store(keyDown, std::memory_order_relaxed);
    }
    return true;
}

void MacHidGamepadAdapter::releaseAllKeys() {
    const bool trusted = cachedAccessibilityTrusted();
    for (uint16_t usage = 0U; usage < static_cast<uint16_t>(pressedKeys_.size()); ++usage) {
        if (!pressedKeys_[usage].exchange(false, std::memory_order_acq_rel)) continue;
        if (!trusted) continue;
        const int32_t keyCode = satellite::hidUsageToMacKeyCode(usage);
        if (keyCode < 0) continue;
        CGEventRef ev = CGEventCreateKeyboardEvent(nullptr, static_cast<CGKeyCode>(keyCode), false);
        if (ev != nullptr) {
            CGEventPost(kCGHIDEventTap, ev);
            CFRelease(ev);
        }
    }
}

bool MacHidGamepadAdapter::submitText(std::string_view utf8) {
    if (utf8.empty() || !cachedAccessibilityTrusted()) return false;
    CFStringRef str =
        CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(utf8.data()),
                                static_cast<CFIndex>(utf8.size()), kCFStringEncodingUTF8, FALSE);
    if (str == nullptr) return false;
    const CFIndex totalLen = CFStringGetLength(str);
    if (totalLen <= 0) {
        CFRelease(str);
        return false;
    }
    // Fixed stack buffer avoids heap allocation on PointerWorker / Control thread.
    std::array<UniChar, 256> utf16{};
    const CFIndex copyLen = std::min<CFIndex>(totalLen, static_cast<CFIndex>(utf16.size()));
    CFStringGetCharacters(str, CFRangeMake(0, copyLen), utf16.data());
    CFRelease(str);

    // CGEventKeyboardSetUnicodeString handles up to 20 UTF-16 code units per event reliably.
    size_t pos = 0U;
    const auto count = static_cast<size_t>(copyLen);
    while (pos < count) {
        const size_t chunk = std::min<size_t>(count - pos, 20U);
        CGEventRef down = CGEventCreateKeyboardEvent(nullptr, 0, true);
        CGEventRef up = CGEventCreateKeyboardEvent(nullptr, 0, false);
        if (down != nullptr) {
            CGEventKeyboardSetUnicodeString(down, static_cast<UniCharCount>(chunk),
                                            utf16.data() + pos);
            CGEventPost(kCGHIDEventTap, down);
            CFRelease(down);
        }
        if (up != nullptr) {
            CGEventKeyboardSetUnicodeString(up, static_cast<UniCharCount>(chunk),
                                            utf16.data() + pos);
            CGEventPost(kCGHIDEventTap, up);
            CFRelease(up);
        }
        pos += chunk;
    }
    return true;
}
#endif
