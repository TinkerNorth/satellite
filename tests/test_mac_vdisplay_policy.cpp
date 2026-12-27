// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/mac_vdisplay_policy.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

void testMacVirtualDisplayPolicy() {
    TEST("evaluateMacVirtualDisplay probes macOS 15+, selectors, HiDPI, HDR10, discrete rates, "
         "and honest blankPhysicalSupported=false");
    MacVirtualDisplayProbe probe;
    probe.osVersion = {15, 2, 0};
    probe.hasCgVirtualDisplayClass = true;
    probe.hasDescriptorClass = true;
    probe.hasSettingsClass = true;
    probe.hasModeClass = true;
    probe.allRequiredSelectorsPresent = true;
    probe.screenCapturePermitted = true;
    probe.appleSilicon = true;
    probe.hevcMain10HardwareAvailable = true;
    probe.maxWindowServerRefreshHz = 240;

    const auto ok = evaluateMacVirtualDisplay(probe, 2560, 1440, 120, 2.0, RefreshMultiplier::X2,
                                              "mac-host-1", "dish-ipad");
    EXPECT(ok.available);
    EXPECT(ok.reason == StrategyReason::None);
    EXPECT(!ok.blankPhysicalSupported);
    EXPECT(ok.hdr10Supported);
    EXPECT(ok.hiDpi);
    EXPECT_EQ(ok.width, 2560U);
    EXPECT_EQ(ok.height, 1440U);
    EXPECT_EQ(ok.selectedRefreshHz, 240U);
    EXPECT(ok.modeCount >= 2U);
    EXPECT(ok.serialNum != 0U);

    // macOS 14.x -> VDisplayOsTooOld
    MacVirtualDisplayProbe oldOs = probe;
    oldOs.osVersion = {14, 6, 0};
    const auto tooOld = evaluateMacVirtualDisplay(oldOs, 1920, 1080, 60, 1.0, RefreshMultiplier::X1,
                                                  "mac-host-1", "dish-ipad");
    EXPECT(!tooOld.available);
    EXPECT(tooOld.reason == StrategyReason::VDisplayOsTooOld);

    // Missing selector -> VDisplayUnsupportedOnOs
    MacVirtualDisplayProbe missingSel = probe;
    missingSel.allRequiredSelectorsPresent = false;
    const auto unsup = evaluateMacVirtualDisplay(missingSel, 1920, 1080, 60, 1.0,
                                                 RefreshMultiplier::X1, "mac-host-1", "dish-ipad");
    EXPECT(!unsup.available);
    EXPECT(unsup.reason == StrategyReason::VDisplayUnsupportedOnOs);
}

void testMacAudioStrategyPolicy() {
    TEST("selectMacAudioStrategy uses CATapMutedWhenTapped on macOS 14.2+ for virtual_sink/auto");
    const auto modern = selectMacAudioStrategy({15, 0, 0}, SoundStrategy::Auto, true, true);
    EXPECT(modern.supported && modern.available);
    EXPECT(modern.active == SoundStrategy::VirtualSink);
    EXPECT(modern.tapBehavior == MacAudioTapBehavior::MutedWhenTapped);
    EXPECT_EQ(std::string(macAudioTapBehaviorName(modern.tapBehavior)),
              std::string("CATapMutedWhenTapped"));

    const auto shared =
        selectMacAudioStrategy({15, 0, 0}, SoundStrategy::LoopbackShared, true, true);
    EXPECT(shared.active == SoundStrategy::LoopbackShared);
    EXPECT(shared.tapBehavior == MacAudioTapBehavior::Unmuted);

    const auto legacy = selectMacAudioStrategy({14, 1, 0}, SoundStrategy::Auto, true, true);
    EXPECT(!legacy.supported && !legacy.available);
    EXPECT(legacy.tapBehavior == MacAudioTapBehavior::Unavailable);

    const auto denied = selectMacAudioStrategy({15, 0, 0}, SoundStrategy::Auto, false, true);
    EXPECT(denied.supported && !denied.available);
}

} // namespace

int main() {
    return satellite::test::runMain("test_mac_vdisplay_policy", [] {
        testMacVirtualDisplayPolicy();
        testMacAudioStrategyPolicy();
    });
}
