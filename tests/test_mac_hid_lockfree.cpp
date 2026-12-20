// SPDX-License-Identifier: LGPL-3.0-or-later

// macOS hot-path lock discipline: MacHidGamepadAdapter's fixed slot table lets
// Receive-role submit and query calls execute with zero tracked mutex
// acquisitions, even without the virtual HID entitlement.
#include "core/tracked_mutex.h"
#include "core/types.h"
#include "platform/macos/mac_hid_gamepad_adapter.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "test_util.h"

namespace {

bool waitFor(const std::atomic<bool>& flag, int deadlineMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadlineMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (flag.load(std::memory_order_acquire)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return flag.load(std::memory_order_acquire);
}

void testHotPathAcquiresZeroLocks() {
    TEST("macOS adapter: submit and query paths acquire zero tracked locks on Receive role");
    MacHidGamepadAdapter adapter;

    lockstats::reset();
    {
        ScopedThreadRole role(ThreadRole::Receive);
        GamepadReport report{};
        MotionReport motion{};
        BatteryReport battery{};
        TouchpadReport touch{};

        const uint32_t serials[] = {0,
                                    1,
                                    2,
                                    static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS),
                                    static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS + 1),
                                    999999};
        for (const uint32_t serial : serials) {
            EXPECT(!adapter.submitReport(serial, report));
            EXPECT(!adapter.submitMotion(serial, motion));
            EXPECT(!adapter.submitBattery(serial, battery));
            EXPECT(!adapter.submitTouchpad(serial, touch));
            EXPECT(!adapter.isDevicePlugged(serial));
            EXPECT(adapter.motionBackendOk(serial));
        }
    }

    const lockstats::Snapshot snap = lockstats::snapshot();
    uint64_t receiveAcquisitions = 0;
    for (const lockstats::LockStats& lock : snap.locks) {
        receiveAcquisitions += lock.role(ThreadRole::Receive).acquisitions;
    }
    EXPECT_EQ(receiveAcquisitions, uint64_t{0});
}

#if SATELLITE_HAS_IOHIDUSERDEVICE
void testOutputFanoutWithoutEntitlement() {
    TEST("macOS adapter: output report fan-out stays functional with the flat slot table");
    MacHidGamepadAdapter adapter;
    std::atomic<bool> sawRumble{false};
    std::atomic<uint16_t> strong{0};
    adapter.setRumbleCallback([&](uint32_t serial, const RumbleReport& r) {
        if (serial != 3) return;
        strong.store(r.strongMagnitude, std::memory_order_release);
        sawRumble.store(true, std::memory_order_release);
    });

    uint8_t out[32] = {};
    out[0] = 0x05;
    out[1] = 0x01; // motors only
    out[4] = 0x10;
    out[5] = 0x80;
    adapter.injectOutputReportForTest(3, out, sizeof(out));
    EXPECT(waitFor(sawRumble, 1000));
    EXPECT_EQ(strong.load(std::memory_order_acquire), static_cast<uint16_t>(0x80 * 257));
}
#endif

} // namespace

int main() {
    return satellite::test::runMain("test_mac_hid_lockfree", [] {
        testHotPathAcquiresZeroLocks();
#if SATELLITE_HAS_IOHIDUSERDEVICE
        testOutputFanoutWithoutEntitlement();
#endif
    });
}
