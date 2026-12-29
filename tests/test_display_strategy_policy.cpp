// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/display_strategy_policy.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

void testEnumParsingAndNames() {
    TEST("display/refresh/hdr/sound enum parsing round-trips valid values and rejects junk");
    for (const auto s : {DisplayStrategy::Auto, DisplayStrategy::VirtualDriverEncode,
                         DisplayStrategy::VirtualCapture, DisplayStrategy::PhysicalMirror}) {
        const auto parsed = parseDisplayStrategy(displayStrategyName(s));
        EXPECT(parsed.has_value() && *parsed == s);
    }
    EXPECT(!parseDisplayStrategy("").has_value());
    EXPECT(!parseDisplayStrategy("virtual").has_value());
    EXPECT(!parseDisplayStrategy("AUTO").has_value());

    for (const auto m : {RefreshMultiplier::X1, RefreshMultiplier::X2, RefreshMultiplier::X4,
                         RefreshMultiplier::Max}) {
        const auto parsed = parseRefreshMultiplier(refreshMultiplierName(m));
        EXPECT(parsed.has_value() && *parsed == m);
    }
    EXPECT(!parseRefreshMultiplier("3x").has_value());

    for (const auto h : {HdrMode::Auto, HdrMode::Sdr, HdrMode::Hdr10}) {
        const auto parsed = parseHdrMode(hdrModeName(h));
        EXPECT(parsed.has_value() && *parsed == h);
    }
    EXPECT(!parseHdrMode("dolby").has_value());

    for (const auto ss :
         {SoundStrategy::Auto, SoundStrategy::VirtualSink, SoundStrategy::LoopbackShared}) {
        const auto parsed = parseSoundStrategy(soundStrategyName(ss));
        EXPECT(parsed.has_value() && *parsed == ss);
    }
    EXPECT(!parseSoundStrategy("mute").has_value());

    EXPECT_EQ(std::string(virtualDisplayDriverIdName(VirtualDisplayDriverId::Satellite)),
              std::string("satellite"));
    EXPECT_EQ(std::string(driverVersionStateName(DriverVersionState::Outdated)),
              std::string("outdated"));
    EXPECT_EQ(std::string(strategyReasonName(StrategyReason::VDisplayNotInstalled)),
              std::string("vdisplayNotInstalled"));
}

void testWindowsFallbackChain() {
    TEST("Windows auto picks Satellite in-driver encode -> virtual capture -> 3rd-party VDD -> "
         "physical mirror");
    DisplayStrategyProbe probe;
    probe.platform = HostPlatform::Windows;
    probe.windowsBuild = WIN11_24H2_BUILD;
    probe.physicalDisplayAvailable = true;
    probe.encoderAvailable = true;
    probe.hostDisplayHdr10 = true;
    probe.hostEncoderHdr10 = true;
    probe.blankPhysicalSupported = true;
    probe.satelliteVddInstalled = true;
    probe.satelliteVddHealthy = true;
    probe.satelliteVddInDriverEncode = true;
    probe.satelliteVddCaptureOnly = true;

    DisplayStrategyRequest req;
    req.configured = DisplayStrategy::Auto;
    req.matchClientMode = true;
    req.blankPhysicalMonitors = true;
    req.hdrMode = HdrMode::Auto;
    req.viewerSupportsHdr10 = true;

    const auto d1 = resolveDisplayStrategy(probe, req);
    EXPECT(!d1.failed);
    EXPECT(d1.active == DisplayStrategy::VirtualDriverEncode);
    EXPECT(d1.virtualDriverId == VirtualDisplayDriverId::Satellite);
    EXPECT(d1.useVirtualDisplay);
    EXPECT(d1.matchClientModeActive);
    EXPECT(d1.hdr10Active);
    EXPECT(d1.blankPhysicalEligible);

    // Without in-driver encode, auto selects Satellite virtual_capture and in-driver reports
    // NotSupported (not a fake driver error).
    probe.satelliteVddInDriverEncode = false;
    const auto d2 = resolveDisplayStrategy(probe, req);
    EXPECT(!d2.failed);
    EXPECT(d2.active == DisplayStrategy::VirtualCapture);
    EXPECT(d2.virtualDriverId == VirtualDisplayDriverId::Satellite);
    EXPECT(d2.useVirtualDisplay);
    EXPECT(d2.strategies[1].reason == StrategyReason::NotSupported);
    EXPECT_EQ(std::string(driverVersionStateName(DriverVersionState::NotInstalled)),
              std::string("notInstalled"));
    EXPECT_EQ(std::string(driverVersionStateName(DriverVersionState::Unhealthy)),
              std::string("unhealthy"));
    EXPECT_EQ(std::string(separateScreenReasonName(SeparateScreenReason::DriverOutdated)),
              std::string("driver_outdated"));
    EXPECT(separateScreenReasonName(SeparateScreenReason::None) == nullptr);

    // Without Satellite VDD, auto selects 3rd-party VDD (SudoVDA).
    probe.satelliteVddInstalled = false;
    probe.satelliteVddHealthy = false;
    probe.satelliteVddCaptureOnly = false;
    probe.thirdPartyVddId = VirtualDisplayDriverId::SudoVda;
    probe.thirdPartyVddAvailable = true;
    const auto d3 = resolveDisplayStrategy(probe, req);
    EXPECT(!d3.failed);
    EXPECT(d3.active == DisplayStrategy::VirtualCapture);
    EXPECT(d3.virtualDriverId == VirtualDisplayDriverId::SudoVda);

    // Without any VDD, auto falls back to physical_mirror and disables blanking.
    probe.thirdPartyVddAvailable = false;
    const auto d4 = resolveDisplayStrategy(probe, req);
    EXPECT(!d4.failed);
    EXPECT(d4.active == DisplayStrategy::PhysicalMirror);
    EXPECT(!d4.useVirtualDisplay);
    EXPECT(!d4.blankPhysicalEligible);

    TEST("Windows pinned virtual_driver_encode fails cleanly when driver not installed or OS too "
         "old");
    req.configured = DisplayStrategy::VirtualDriverEncode;
    const auto pinnedMissing = resolveDisplayStrategy(probe, req);
    EXPECT(pinnedMissing.failed);
    EXPECT(pinnedMissing.reason == StrategyReason::VDisplayNotInstalled);

    probe.windowsBuild = 19045U; // Windows 10 < Win11 22H2
    const auto pinnedOldOs = resolveDisplayStrategy(probe, req);
    EXPECT(pinnedOldOs.failed);
    EXPECT(pinnedOldOs.reason == StrategyReason::VDisplayOsTooOld);
}

void testLinuxAndMacStrategies() {
    TEST("Linux and macOS never claim virtual_driver_encode and resolve virtual_capture -> mirror");
    DisplayStrategyProbe linuxProbe;
    linuxProbe.platform = HostPlatform::Linux;
    linuxProbe.linuxVddId = VirtualDisplayDriverId::KWin;
    linuxProbe.linuxVddAvailable = true;
    linuxProbe.physicalDisplayAvailable = true;
    linuxProbe.encoderAvailable = true;
    linuxProbe.blankPhysicalSupported = true;

    DisplayStrategyRequest req;
    req.configured = DisplayStrategy::Auto;
    req.blankPhysicalMonitors = true;

    const auto dl = resolveDisplayStrategy(linuxProbe, req);
    EXPECT(!dl.failed);
    EXPECT(dl.active == DisplayStrategy::VirtualCapture);
    EXPECT(dl.virtualDriverId == VirtualDisplayDriverId::KWin);
    EXPECT(dl.blankPhysicalEligible);
    EXPECT(!dl.strategies[1].supported); // virtual_driver_encode not supported on Linux

    DisplayStrategyProbe macProbe;
    macProbe.platform = HostPlatform::MacOS;
    macProbe.macVddAvailable = true;
    macProbe.physicalDisplayAvailable = true;
    macProbe.encoderAvailable = true;
    macProbe.blankPhysicalSupported = false; // Honest macOS invariant
    macProbe.hostDisplayHdr10 = true;
    macProbe.hostEncoderHdr10 = true;

    req.hdrMode = HdrMode::Sdr;
    req.viewerSupportsHdr10 = true;
    const auto dm = resolveDisplayStrategy(macProbe, req);
    EXPECT(!dm.failed);
    EXPECT(dm.active == DisplayStrategy::VirtualCapture);
    EXPECT(dm.virtualDriverId == VirtualDisplayDriverId::CgVirtualDisplay);
    EXPECT(!dm.blankPhysicalEligible);
    EXPECT(!dm.hdr10Active); // forced SDR
}

void testSoundStrategyAndLayer1BlankingInvariant() {
    TEST("sound strategy resolves auto -> virtual_sink -> loopback_shared and honors mute guard");
    SoundStrategyProbe probe;
    probe.platform = HostPlatform::Windows;
    probe.virtualSinkSupported = true;
    probe.virtualSinkAvailable = true;
    probe.loopbackSupported = true;
    probe.loopbackAvailable = true;
    probe.periodMs = 5.0;

    const auto a = resolveSoundStrategy(probe, SoundStrategy::Auto);
    EXPECT(!a.failed);
    EXPECT(a.active == SoundStrategy::VirtualSink);
    EXPECT(a.muteLocalSpeakers);
    EXPECT(!a.fallbackFromMuteGuard);

    probe.virtualSinkAvailable = false;
    probe.muteBreaksLoopback = true;
    const auto b = resolveSoundStrategy(probe, SoundStrategy::Auto);
    EXPECT(!b.failed);
    EXPECT(b.active == SoundStrategy::LoopbackShared);
    EXPECT(!b.muteLocalSpeakers);
    EXPECT(b.fallbackFromMuteGuard);

    // Pinned virtual_sink under mute-breaks-loopback falls back safely rather than sending silence
    const auto guarded = resolveSoundStrategy(probe, SoundStrategy::VirtualSink);
    EXPECT(!guarded.failed);
    EXPECT(guarded.active == SoundStrategy::LoopbackShared);
    EXPECT(guarded.fallbackFromMuteGuard);

    // Pinned virtual_sink when unavailable without mute-guard fails explicitly
    probe.muteBreaksLoopback = false;
    const auto pinned = resolveSoundStrategy(probe, SoundStrategy::VirtualSink);
    EXPECT(pinned.failed);
    EXPECT(pinned.reason == StrategyReason::SoundVirtualUnavailable);

    TEST("Layer 1 zero-lockout invariant: physical blanking requires live virtual display with "
         ">= 1 frame delivered");
    EXPECT(!canBlankPhysicalMonitors(false, true, true, true, 10));
    EXPECT(!canBlankPhysicalMonitors(true, false, true, true, 10));
    EXPECT(!canBlankPhysicalMonitors(true, true, false, true, 10));
    EXPECT(!canBlankPhysicalMonitors(true, true, true, false, 10));
    EXPECT(!canBlankPhysicalMonitors(true, true, true, true, 0));
    EXPECT(canBlankPhysicalMonitors(true, true, true, true, 1));
}

} // namespace

int main() {
    return satellite::test::runMain("test_display_strategy_policy", [] {
        testEnumParsingAndNames();
        testWindowsFallbackChain();
        testLinuxAndMacStrategies();
        testSoundStrategyAndLayer1BlankingInvariant();
    });
}
