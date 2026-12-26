// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure decision policy tests for Linux capture backend selection, multi-GPU +
// software encoder cascade, Fedora stock-Mesa detection, and Linux sound selection.
#include "core/screen/linux_picture_policy.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

LinuxRenderNodeProbe amdMesaWithEncode(bool matchesCapture = true) {
    LinuxRenderNodeProbe node;
    node.devicePath = "/dev/dri/renderD128";
    node.gpuName = "AMD Radeon RX 7800 XT";
    node.driverVendor = "Mesa Gallium driver 24.2.0 for AMD Radeon RX 7800 XT";
    node.vendorId = 0x1002;
    node.matchesCaptureGpu = matchesCapture;
    node.vaapiDriverLoaded = true;
    node.vaapiHasH264Encode = true;
    node.vaapiHasHevcEncode = true;
    node.vaapiHasLowPowerH264 = false;
    node.vaapiHasLowPowerHevc = false;
    node.vaapiHasDecodeOrVpp = true;
    node.maxWidth = 4096;
    node.maxHeight = 2304;
    return node;
}

LinuxRenderNodeProbe fedoraStockMesaAmd() {
    LinuxRenderNodeProbe node;
    node.devicePath = "/dev/dri/renderD128";
    node.gpuName = "AMD Radeon RX 7800 XT";
    node.driverVendor = "Mesa Gallium driver 24.2.0 for AMD Radeon RX 7800 XT (radeonsi)";
    node.vendorId = 0x1002;
    node.matchesCaptureGpu = true;
    node.vaapiDriverLoaded = true;
    node.vaapiHasH264Encode = false;
    node.vaapiHasHevcEncode = false;
    node.vaapiHasDecodeOrVpp = true;
    return node;
}

LinuxRenderNodeProbe intelIhd(bool matchesCapture = true, bool lowPower = true) {
    LinuxRenderNodeProbe node;
    node.devicePath = "/dev/dri/renderD129";
    node.gpuName = "Intel Arc A770";
    node.driverVendor = "Intel iHD driver for Intel(R) Gen Graphics";
    node.vendorId = 0x8086;
    node.matchesCaptureGpu = matchesCapture;
    node.vaapiDriverLoaded = true;
    node.vaapiHasH264Encode = true;
    node.vaapiHasHevcEncode = true;
    node.vaapiHasLowPowerH264 = lowPower;
    node.vaapiHasLowPowerHevc = lowPower;
    node.vaapiHasDecodeOrVpp = true;
    node.maxWidth = 4096;
    node.maxHeight = 4096;
    return node;
}

void testCaptureSelection() {
    TEST(
        "Wayland without restore token and non-interactive returns NotPermitted without prompting");
    LinuxSessionProbe wayland;
    wayland.sessionType = "wayland";
    wayland.hasWaylandDisplay = true;
    wayland.hasX11Display = true; // XWayland present, must NOT silently fall back to X11
    wayland.portalAvailable = true;
    wayland.pipeWireAvailable = true;
    wayland.hasRestoreToken = false;
    wayland.interactiveAllowed = false;
    wayland.x11Available = true;
    wayland.hasDisplayOutput = true;
    const LinuxCaptureDecision denied = selectLinuxCapture(wayland);
    EXPECT(denied.backend == LinuxCaptureBackend::WaylandPortalPipeWire);
    EXPECT(denied.reason == PictureReason::NotPermitted);
    EXPECT(denied.needsInteractiveConsent);
    EXPECT(denied.canPromptInteractive);

    TEST("Wayland with persisted restore token starts silently with Ready");
    wayland.hasRestoreToken = true;
    const LinuxCaptureDecision restored = selectLinuxCapture(wayland);
    EXPECT(restored.backend == LinuxCaptureBackend::WaylandPortalPipeWire);
    EXPECT(restored.reason == PictureReason::None);
    EXPECT(!restored.needsInteractiveConsent);
    EXPECT(restored.canPromptInteractive);

    TEST("Wayland with explicit interactive operator trigger permits portal consent");
    wayland.hasRestoreToken = false;
    wayland.interactiveAllowed = true;
    const LinuxCaptureDecision interactive = selectLinuxCapture(wayland);
    EXPECT(interactive.backend == LinuxCaptureBackend::WaylandPortalPipeWire);
    EXPECT(interactive.reason == PictureReason::None);
    EXPECT(!interactive.needsInteractiveConsent);

    TEST("Wayland missing xdg-desktop-portal or PipeWire reports actionable GraphicsFailed");
    wayland.portalAvailable = false;
    const LinuxCaptureDecision noPortal = selectLinuxCapture(wayland);
    EXPECT(noPortal.backend == LinuxCaptureBackend::None);
    EXPECT(noPortal.reason == PictureReason::GraphicsFailed);
    EXPECT(noPortal.detail.find("xdg-desktop-portal") != std::string::npos);

    TEST("X11 session captures directly via MIT-SHM/XDamage without needing portal consent");
    LinuxSessionProbe x11;
    x11.sessionType = "x11";
    x11.hasX11Display = true;
    x11.x11Available = true;
    x11.hasDisplayOutput = true;
    x11.displayWidth = 2560;
    x11.displayHeight = 1440;
    x11.displayRefreshHz = 144;
    const LinuxCaptureDecision x11Decision = selectLinuxCapture(x11);
    EXPECT(x11Decision.backend == LinuxCaptureBackend::X11Shm);
    EXPECT(x11Decision.reason == PictureReason::None);
    EXPECT(!x11Decision.needsInteractiveConsent);
    EXPECT(!x11Decision.canPromptInteractive);

    TEST("X11 with no active monitor reports NoDisplay");
    x11.hasDisplayOutput = false;
    EXPECT(selectLinuxCapture(x11).reason == PictureReason::NoDisplay);

    TEST("Headless session with neither Wayland nor X11 reports NoDisplay");
    LinuxSessionProbe headless;
    headless.sessionType = "tty";
    EXPECT(selectLinuxCapture(headless).reason == PictureReason::NoDisplay);
}

void testEncoderCascade() {
    TEST("NVENC wins first in cascade when available");
    LinuxEncoderInventory inv;
    inv.nvencAvailable = true;
    inv.nvencGpuName = "NVIDIA GeForce RTX 4080";
    inv.nvencH264 = true;
    inv.nvencHevc = true;
    inv.nvencMaxWidth = 4096;
    inv.nvencMaxHeight = 4096;
    inv.vaapiNodes.push_back(amdMesaWithEncode(true));
    inv.vulkanVideoAvailable = true;
    inv.vulkanH264 = true;
    inv.openH264Available = true;
    const LinuxEncoderDecision nv = selectLinuxEncoder(inv);
    EXPECT(nv.kind == LinuxEncoderKind::Nvenc);
    EXPECT(nv.reason == PictureReason::None);
    EXPECT(!nv.isSoftware);
    EXPECT_EQ(nv.encoderName, std::string("NVIDIA GeForce RTX 4080 (NVENC)"));
    EXPECT_EQ(nv.encoderCount, uint8_t{2});
    EXPECT_EQ(nv.maxReferenceDistance, 1U);
    EXPECT(nv.encoders[0].codec == VideoCodec::Hevc);
    EXPECT(nv.encoders[1].codec == VideoCodec::H264);

    TEST("VA-API comes second and picks capture-GPU matching render node on multi-GPU hosts");
    inv.nvencAvailable = false;
    inv.vaapiNodes.clear();
    inv.vaapiNodes.push_back(amdMesaWithEncode(/*matchesCapture=*/false));
    inv.vaapiNodes.push_back(intelIhd(/*matchesCapture=*/true, /*lowPower=*/true));
    const LinuxEncoderDecision va = selectLinuxEncoder(inv);
    EXPECT(va.kind == LinuxEncoderKind::Vaapi);
    EXPECT(va.reason == PictureReason::None);
    EXPECT_EQ(va.selectedDevicePath, std::string("/dev/dri/renderD129"));
    EXPECT_EQ(va.encoderName, std::string("Intel Arc A770 (VA-API)"));

    TEST("Vulkan Video comes third when VA-API lacks codecs (immune to Fedora VA-API split)");
    inv.vaapiNodes.clear();
    inv.vaapiNodes.push_back(fedoraStockMesaAmd());
    inv.vulkanVideoAvailable = true;
    inv.vulkanGpuName = "AMD Radeon RX 7800 XT";
    inv.vulkanH264 = true;
    inv.vulkanHevc = true;
    inv.vulkanMaxWidth = 4096;
    inv.vulkanMaxHeight = 2160;
    const LinuxEncoderDecision vk = selectLinuxEncoder(inv);
    EXPECT(vk.kind == LinuxEncoderKind::VulkanVideo);
    EXPECT(vk.reason == PictureReason::None);
    EXPECT(!vk.isSoftware);
    EXPECT_EQ(vk.encoderName, std::string("AMD Radeon RX 7800 XT (Vulkan Video)"));

    TEST("Software OpenH264 fallback reports Ready with Fedora stock-Mesa hint when Mesa lacks "
         "encode codecs");
    inv.vulkanVideoAvailable = false;
    inv.openH264Available = true;
    const LinuxEncoderDecision swFedora = selectLinuxEncoder(inv);
    EXPECT(swFedora.kind == LinuxEncoderKind::OpenH264);
    EXPECT(swFedora.reason == PictureReason::None);
    EXPECT(swFedora.isSoftware);
    EXPECT(swFedora.fedoraStockMesaDetected);
    EXPECT_EQ(swFedora.encoderName, std::string("Software encoding (OpenH264)"));
    EXPECT(swFedora.detail.find("hardware encoding codecs") != std::string::npos);
    EXPECT(swFedora.detail.find("Vulkan Video") != std::string::npos);
    EXPECT_EQ(swFedora.encoderCount, uint8_t{1});
    EXPECT_EQ(swFedora.maxReferenceDistance, 1U);
    EXPECT(swFedora.encoders[0].codec == VideoCodec::H264);

    TEST("Software OpenH264 on VM / llvmpipe (no VA-API driver) gives calm general notice");
    inv.vaapiNodes.clear();
    const LinuxEncoderDecision swVm = selectLinuxEncoder(inv);
    EXPECT(swVm.kind == LinuxEncoderKind::OpenH264);
    EXPECT(swVm.reason == PictureReason::None);
    EXPECT(swVm.isSoftware);
    EXPECT(!swVm.fedoraStockMesaDetected);
    EXPECT(swVm.detail.find("no hardware encoder was found") != std::string::npos);

    TEST("No hardware encoder and no libopenh264 reports PictureReason::NoEncoder (NotSupported)");
    inv.openH264Available = false;
    const LinuxEncoderDecision none = selectLinuxEncoder(inv);
    EXPECT(none.kind == LinuxEncoderKind::None);
    EXPECT(none.reason == PictureReason::NoEncoder);
    EXPECT(faultOf(none.reason) == MediaFault::NotSupported);
}

void testCombinedSupportOrder() {
    TEST("NoEncoder (NotSupported) takes precedence over NoDisplay / NotPermitted");
    LinuxSessionProbe headless;
    LinuxEncoderInventory emptyEnc;
    const LinuxPictureDecision d = evaluateLinuxPictureSupport(headless, emptyEnc);
    EXPECT(d.support.reason == PictureReason::NoEncoder);
    EXPECT(faultOf(d.support.reason) == MediaFault::NotSupported);

    TEST("With OpenH264 available on Wayland without token, reason is NotPermitted (switch stays "
         "live)");
    LinuxSessionProbe wayland;
    wayland.sessionType = "wayland";
    wayland.hasWaylandDisplay = true;
    wayland.portalAvailable = true;
    wayland.pipeWireAvailable = true;
    LinuxEncoderInventory sw;
    sw.openH264Available = true;
    const LinuxPictureDecision perm = evaluateLinuxPictureSupport(wayland, sw);
    EXPECT(perm.support.reason == PictureReason::NotPermitted);
    EXPECT(faultOf(perm.support.reason) == MediaFault::BackendUnavailable);

    TEST("Ready X11 + VA-API populates HostScreen dimensions, refreshHz, encoders and name");
    LinuxSessionProbe x11;
    x11.sessionType = "x11";
    x11.hasX11Display = true;
    x11.x11Available = true;
    x11.hasDisplayOutput = true;
    x11.displayWidth = 2560;
    x11.displayHeight = 1440;
    x11.displayRefreshHz = 120;
    LinuxEncoderInventory hw;
    hw.vaapiNodes.push_back(amdMesaWithEncode(true));
    const LinuxPictureDecision ready = evaluateLinuxPictureSupport(x11, hw);
    EXPECT(ready.support.reason == PictureReason::None);
    EXPECT_EQ(ready.support.screen.width, 2560U);
    EXPECT_EQ(ready.support.screen.height, 1440U);
    EXPECT_EQ(ready.support.screen.refreshHz, 120U);
    EXPECT_EQ(ready.support.screen.encoderCount, uint8_t{2});
    EXPECT_EQ(ready.support.encoderName, std::string("AMD Radeon RX 7800 XT (VA-API)"));
}

void testSoundSelection() {
    TEST("PipeWire is preferred over PulseAudio when reachable with an output sink");
    LinuxSoundProbe probe;
    probe.pipeWireLibAvailable = true;
    probe.pipeWireDaemonReachable = true;
    probe.pipeWireHasOutputSink = true;
    probe.pipeWireOutputName = "USB Audio DAC";
    probe.pulseLibAvailable = true;
    probe.pulseDaemonReachable = true;
    probe.pulseHasOutputSink = true;
    probe.pulseOutputName = "Pulse Sink";
    const LinuxSoundDecision pw = selectLinuxSound(probe);
    EXPECT(pw.backend == LinuxSoundBackend::PipeWire);
    EXPECT(pw.support.reason == SoundReason::None);
    EXPECT_EQ(pw.support.outputName, std::string("USB Audio DAC"));

    TEST("PulseAudio fallback activates when PipeWire is absent or unreachable");
    probe.pipeWireDaemonReachable = false;
    const LinuxSoundDecision pa = selectLinuxSound(probe);
    EXPECT(pa.backend == LinuxSoundBackend::PulseAudio);
    EXPECT(pa.support.reason == SoundReason::None);
    EXPECT_EQ(pa.support.outputName, std::string("Pulse Sink"));

    TEST("Reachable daemon with zero audio output sinks returns SoundReason::NoOutput");
    probe.pipeWireDaemonReachable = true;
    probe.pipeWireHasOutputSink = false;
    probe.pulseHasOutputSink = false;
    const LinuxSoundDecision noOut = selectLinuxSound(probe);
    EXPECT(noOut.support.reason == SoundReason::NoOutput);

    TEST("Neither PipeWire nor PulseAudio available returns SoundReason::CaptureFailed");
    LinuxSoundProbe none;
    const LinuxSoundDecision fail = selectLinuxSound(none);
    EXPECT(fail.backend == LinuxSoundBackend::None);
    EXPECT(fail.support.reason == SoundReason::CaptureFailed);
}

} // namespace

int main() {
    return satellite::test::runMain("test_linux_picture_policy", [] {
        testCaptureSelection();
        testEncoderCascade();
        testCombinedSupportOrder();
        testSoundSelection();
    });
}
