// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_recovery.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

void testSixLevelStallLadder() {
    TEST("VDisplayRecoveryLadder escalates levels 1 -> 2 -> 3 -> 4 -> 5 -> 6 and resets on "
         "healthy frame");
    VDisplayRecoveryLadder ladder(DisplayStrategy::Auto);
    EXPECT(!ladder.bypassDisabled());
    EXPECT(!ladder.onBypassHoldMeasured(50'000U));
    EXPECT(ladder.onBypassHoldMeasured(VDISPLAY_BYPASS_HOLD_CAP_US + 1U));
    EXPECT(ladder.bypassDisabled());

    const auto s0 = ladder.onStallProgress(500U, 1U);
    EXPECT(s0.action == VDisplayRecoveryAction::None);

    // Level 1 at 1000 ms (or 3 empty outputs)
    const auto s1 = ladder.onStallProgress(VDISPLAY_STALL_LEVEL1_MS, 0U);
    EXPECT(s1.action == VDisplayRecoveryAction::ResetEncoderInPlace);
    EXPECT_EQ(s1.level, uint8_t{1});

    // Level 2 at 2000 ms disables zero-copy bypass
    const auto s2 = ladder.onStallProgress(VDISPLAY_STALL_LEVEL2_MS, 0U);
    EXPECT(s2.action == VDisplayRecoveryAction::RecycleSwapChainPool);
    EXPECT_EQ(s2.level, uint8_t{2});
    EXPECT(s2.disableZeroCopyBypass);

    // Level 3 at 3000 ms
    const auto s3 = ladder.onStallProgress(VDISPLAY_STALL_LEVEL3_MS, 0U);
    EXPECT(s3.action == VDisplayRecoveryAction::ConsoleWakeRecommitMode);
    EXPECT_EQ(s3.level, uint8_t{3});

    // Healthy frame resets transient levels 1..3
    ladder.onFrameDelivered();
    EXPECT_EQ(ladder.currentLevel(), uint8_t{0});
    EXPECT(ladder.onStallProgress(0U, VDISPLAY_EMPTY_OUTPUT_TRIGGER).action ==
           VDisplayRecoveryAction::ResetEncoderInPlace);

    // Level 4: driver encoder wedge downgrades to virtual_capture
    const auto s4 = ladder.onDriverEncoderWedge();
    EXPECT(s4.action == VDisplayRecoveryAction::DowngradeToVirtualCapture);
    EXPECT_EQ(s4.level, uint8_t{4});
    EXPECT(ladder.downgradedToVirtualCapture());

    // Level 5: WUDFHost departure allows at most 1 SwDevice recycle per session
    const auto s5 = ladder.onHostDeviceDeparture();
    EXPECT(s5.action == VDisplayRecoveryAction::RecycleSoftwareDevice);
    EXPECT_EQ(s5.level, uint8_t{5});
    EXPECT_EQ(ladder.swDeviceRecyclesUsed(), 1U);

    // Level 6 (auto): second departure falls back to physical_mirror & restores physical monitors
    const auto s6 = ladder.onHostDeviceDeparture();
    EXPECT(s6.action == VDisplayRecoveryAction::FallbackToPhysicalMirror);
    EXPECT_EQ(s6.level, uint8_t{6});
    EXPECT(s6.restorePhysicalMonitorsFirst);
    EXPECT(s6.bumpScreenEpoch);

    TEST("pinned virtual_driver_encode ends with FailStream at Level 6 instead of silent mirror");
    VDisplayRecoveryLadder pinned(DisplayStrategy::VirtualDriverEncode);
    EXPECT(pinned.onHostDeviceDeparture().action == VDisplayRecoveryAction::RecycleSoftwareDevice);
    const auto terminal = pinned.onHostDeviceDeparture();
    EXPECT(terminal.action == VDisplayRecoveryAction::FailStream);
    EXPECT(terminal.restorePhysicalMonitorsFirst);
    EXPECT_EQ(std::string(vdisplayRecoveryActionName(terminal.action)), std::string("failStream"));
}

void testBlankingConfirmGuard() {
    TEST("BlankingConfirmGuard confirms within 15s and auto-rolls back after deadline");
    BlankingConfirmGuard guard(15'000);
    EXPECT(guard.state() == BlankingConfirmState::Idle);
    guard.beginPending(1000);
    EXPECT(guard.pending());
    EXPECT_EQ(guard.remainingMs(6000), 10'000);
    EXPECT(!guard.tick(15'999));
    EXPECT(guard.confirm(15'999));
    EXPECT(guard.state() == BlankingConfirmState::Confirmed);
    EXPECT(!guard.tick(99'999));

    // Timeout triggers exact-once rollback
    guard.beginPending(20'000);
    EXPECT(!guard.tick(34'999));
    EXPECT(guard.tick(35'000));
    EXPECT(guard.state() == BlankingConfirmState::RolledBack);
    EXPECT(!guard.tick(36'000));
    EXPECT(!guard.confirm(36'000));

    // Cancel clears pending state
    guard.beginPending(50'000);
    guard.cancel();
    EXPECT(guard.state() == BlankingConfirmState::Idle);
    EXPECT_EQ(guard.remainingMs(50'000), 0);
}

} // namespace

int main() {
    return satellite::test::runMain("test_vdisplay_recovery", [] {
        testSixLevelStallLadder();
        testBlankingConfirmGuard();
    });
}
