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

template <typename Pred> bool waitFor(Pred&& pred, int deadlineMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadlineMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

void testHotPathAcquiresZeroLocks() {
    TEST("macOS adapter: submit and query paths acquire zero tracked locks on Receive role "
         "(unplugged and plugged fake slot)");
    MacHidGamepadAdapter adapter;
    adapter.plugFakeSlotForTest(1, true);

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
            const bool plugged = (serial == 1);
            EXPECT_EQ(adapter.isDevicePlugged(serial), plugged);
            // Fake slot exercises the full lock-free slot-read + DS4 report packing path and
            // returns true without touching IOKit; unplugged serials return false.
            EXPECT_EQ(adapter.submitReport(serial, report), plugged);
            EXPECT_EQ(adapter.submitMotion(serial, motion), plugged);
            EXPECT_EQ(adapter.submitBattery(serial, battery), plugged);
            EXPECT_EQ(adapter.submitTouchpad(serial, touch), plugged);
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
    TEST("macOS adapter: steady-state output report fan-out takes zero tracked locks on "
         "BackendWorker role");
    MacHidGamepadAdapter adapter;
    std::atomic<int> rumbleHits{0};
    std::atomic<uint16_t> strong{0};
    adapter.setRumbleCallback([&](uint32_t serial, const RumbleReport& r) {
        if (serial != 3) return;
        strong.store(r.strongMagnitude, std::memory_order_release);
        rumbleHits.fetch_add(1, std::memory_order_release);
    });

    uint8_t out[32] = {};
    out[0] = 0x05;
    out[1] = 0x01; // motors only
    out[4] = 0x10;
    out[5] = 0x80;
    // Warm the callback cache on first report (1 cold acquisition of machid.callbacks).
    adapter.injectOutputReportForTest(3, out, sizeof(out));
    EXPECT(waitFor([&] { return rumbleHits.load(std::memory_order_acquire) >= 1; }, 1000));
    EXPECT_EQ(strong.load(std::memory_order_acquire), static_cast<uint16_t>(0x80 * 257));

    // Steady-state reports with unchanged callbacks must acquire ZERO tracked locks!
    lockstats::reset();
    for (int i = 0; i < 64; ++i) {
        ScopedThreadRole role(ThreadRole::BackendWorker);
        adapter.injectOutputReportForTest(3, out, sizeof(out));
    }
    EXPECT(waitFor([&] { return rumbleHits.load(std::memory_order_acquire) >= 65; }, 1000));
    const lockstats::Snapshot snap = lockstats::snapshot();
    uint64_t backendAcquisitions = 0;
    for (const lockstats::LockStats& lock : snap.locks) {
        backendAcquisitions += lock.role(ThreadRole::BackendWorker).acquisitions;
    }
    EXPECT_EQ(backendAcquisitions, uint64_t{0});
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
