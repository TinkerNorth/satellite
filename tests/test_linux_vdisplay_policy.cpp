// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/linux_vdisplay_policy.h"
#include "core/screen/linux_zerocopy_ladder.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

void testCompositorDetectionAndVirtualOutputSelection() {
    TEST("detectLinuxCompositor identifies KWin, Mutter, Hyprland, Sway, Gamescope, and X11");
    LinuxCompositorProbe kwin;
    kwin.xdgCurrentDesktop = "KDE";
    kwin.xdgSessionType = "wayland";
    kwin.kwinVersionMajor = 6;
    kwin.kwinVersionMinor = 6;
    kwin.kwinScreenCastAvailable = true;
    kwin.extImageCopyCaptureSupported = true;
    EXPECT(detectLinuxCompositor(kwin) == LinuxCompositor::KWin);
    const auto dKwin = selectLinuxVirtualDisplay(kwin, 3);
    EXPECT(dKwin.available);
    EXPECT(dKwin.backend == LinuxVDisplayBackend::KWinScreenCast);
    EXPECT(dKwin.driverId == VirtualDisplayDriverId::KWin);
    EXPECT(!dKwin.hdr10Supported);
    EXPECT(dKwin.blankPhysicalSupported);
    EXPECT(dKwin.preferExtImageCopyCapture);
    EXPECT_EQ(dKwin.maxRefreshHz, 500U);
    EXPECT_EQ(dKwin.virtualOutputName, std::string("Satellite"));

    // KWin < 6.6 is 60 Hz ceiling
    kwin.kwinVersionMinor = 5;
    EXPECT_EQ(selectLinuxVirtualDisplay(kwin, 1).maxRefreshHz, 60U);

    LinuxCompositorProbe mutter;
    mutter.xdgCurrentDesktop = "ubuntu:GNOME";
    mutter.xdgSessionType = "wayland";
    mutter.mutterVersionMajor = 48;
    mutter.mutterScreenCastAvailable = true;
    EXPECT(detectLinuxCompositor(mutter) == LinuxCompositor::Mutter);
    const auto dMutter = selectLinuxVirtualDisplay(mutter, 2);
    EXPECT(dMutter.available);
    EXPECT(dMutter.backend == LinuxVDisplayBackend::MutterScreenCast);
    EXPECT(!dMutter.hdr10Supported);
    EXPECT_EQ(dMutter.maxRefreshHz, 240U);

    LinuxCompositorProbe hypr;
    hypr.hyprlandInstanceSignature = "abc123";
    hypr.extImageCopyCaptureSupported = true;
    EXPECT(detectLinuxCompositor(hypr) == LinuxCompositor::Hyprland);
    const auto dHypr = selectLinuxVirtualDisplay(hypr, 4);
    EXPECT(dHypr.available);
    EXPECT(dHypr.backend == LinuxVDisplayBackend::HyprlandHeadless);
    EXPECT(dHypr.hdr10Supported);
    EXPECT_EQ(dHypr.virtualOutputName, std::string("SAT-VD-4"));

    LinuxCompositorProbe sway;
    sway.swaySock = "/run/user/1000/sway-ipc.sock";
    EXPECT(detectLinuxCompositor(sway) == LinuxCompositor::Sway);
    const auto dSway = selectLinuxVirtualDisplay(sway, 1);
    EXPECT(dSway.available);
    EXPECT(dSway.backend == LinuxVDisplayBackend::SwayHeadless);
    EXPECT(!dSway.hdr10Supported);
    EXPECT_EQ(dSway.virtualOutputName, std::string("HEADLESS-1"));

    // Gamescope app override wins when requested and available
    kwin.gamescopeAvailable = true;
    kwin.gamescopeHdrSupported = true;
    kwin.wantGamescopeForApp = true;
    const auto dGs = selectLinuxVirtualDisplay(kwin, 1);
    EXPECT(dGs.available);
    EXPECT(dGs.backend == LinuxVDisplayBackend::GamescopeHeadless);
    EXPECT(dGs.hdr10Supported);

    LinuxCompositorProbe x11;
    x11.xdgSessionType = "x11";
    EXPECT(detectLinuxCompositor(x11) == LinuxCompositor::X11);
    EXPECT(!selectLinuxVirtualDisplay(x11, 1).available);
}

void testLinuxAudioPolicy() {
    TEST("selectLinuxAudioStrategy prefers PipeWire 240-frame null sink and degrades cleanly");
    const auto pw = selectLinuxAudioStrategy(SoundStrategy::Auto, true, true);
    EXPECT(pw.active == SoundStrategy::VirtualSink);
    EXPECT(pw.createPipeWireNullSink);
    EXPECT_EQ(pw.forceQuantumFrames, LINUX_PW_VIRTUAL_SINK_QUANTUM);

    const auto loopback = selectLinuxAudioStrategy(SoundStrategy::LoopbackShared, true, true);
    EXPECT(loopback.active == SoundStrategy::LoopbackShared);
    EXPECT(!loopback.createPipeWireNullSink);

    const auto pulseOnly = selectLinuxAudioStrategy(SoundStrategy::Auto, false, true);
    EXPECT(pulseOnly.active == SoundStrategy::LoopbackShared);
    EXPECT(!pulseOnly.createPipeWireNullSink);
}

void testZeroCopyLadderDemotionAndFences() {
    TEST("LinuxZeroCopyLadder demotes after 3 strikes across the full 4-tier capture ladder");
    LinuxZeroCopyCapabilities caps;
    caps.hasExtImageCopy = true;
    caps.hasDmaBuf = true;
    caps.hasExplicitSyncObj = true;
    caps.hasImplicitSyncFile = true;
    caps.hasPipeWireDmaBuf = true;
    caps.hasPipeWireMemFd = true;
    caps.hasShm = true;
    caps.encoderSupportsDmaBuf = true;

    LinuxZeroCopyLadder ladder(caps);
    EXPECT(ladder.currentPath() == LinuxCapturePath::ExtImageCopyDmaBuf);
    EXPECT(ladder.isZeroCopy());
    EXPECT(ladder.fenceMode() == DmaBufFenceMode::ExplicitDrmSyncObj);

    // 2 failures + 1 success resets strike budget without demoting
    EXPECT(!ladder.recordFailure());
    EXPECT(!ladder.recordFailure());
    EXPECT_EQ(ladder.consecutiveStrikes(), 2U);
    ladder.recordSuccess();
    EXPECT_EQ(ladder.consecutiveStrikes(), 0U);
    EXPECT(ladder.currentPath() == LinuxCapturePath::ExtImageCopyDmaBuf);

    // 3 strikes -> PipeWireDmaBuf
    EXPECT(!ladder.recordFailure());
    EXPECT(!ladder.recordFailure());
    EXPECT(ladder.recordFailure());
    EXPECT(ladder.currentPath() == LinuxCapturePath::PipeWireDmaBuf);
    EXPECT(ladder.isZeroCopy());
    EXPECT_EQ(ladder.demotions(), 1U);

    // 3 more strikes -> PipeWireMemFd (not zero-copy, no DMA-BUF fence)
    EXPECT(!ladder.recordFailure());
    EXPECT(!ladder.recordFailure());
    EXPECT(ladder.recordFailure());
    EXPECT(ladder.currentPath() == LinuxCapturePath::PipeWireMemFd);
    EXPECT(!ladder.isZeroCopy());
    EXPECT(ladder.fenceMode() == DmaBufFenceMode::None);

    // 3 more strikes -> ShmCpu
    EXPECT(!ladder.recordFailure());
    EXPECT(!ladder.recordFailure());
    EXPECT(ladder.recordFailure());
    EXPECT(ladder.currentPath() == LinuxCapturePath::ShmCpu);
    EXPECT_EQ(ladder.demotions(), 3U);

    // Implicit sync file when drm_syncobj is absent
    caps.hasExplicitSyncObj = false;
    ladder.reset(caps);
    EXPECT(ladder.fenceMode() == DmaBufFenceMode::ImplicitSyncFile);
    EXPECT_EQ(std::string(linuxCapturePathName(LinuxCapturePath::ExtImageCopyDmaBuf)),
              std::string("ext-image-copy-dmabuf"));
    EXPECT_EQ(std::string(dmaBufFenceModeName(DmaBufFenceMode::ImplicitSyncFile)),
              std::string("implicit-sync-file"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_vdisplay_policy", [] {
        testCompositorDetectionAndVirtualOutputSelection();
        testLinuxAudioPolicy();
        testZeroCopyLadderDemotionAndFences();
    });
}
