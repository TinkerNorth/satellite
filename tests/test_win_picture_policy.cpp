// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/picture_link.h"
#include "core/screen/win_picture_policy.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

WinEncoderProbeResult makeReadyProbe(WinEncoderBackend backend, uint32_t luidLow,
                                     const std::string& adapterName, bool hevc = true) {
    WinEncoderProbeResult probe;
    probe.backend = backend;
    probe.status = WinProbeStatus::Ready;
    probe.adapterLuidLow = luidLow;
    probe.adapterName = adapterName;
    probe.codecs[0] = {VideoCodec::H264, 4096, 4096};
    probe.codecCount = 1;
    if (hevc) {
        probe.codecs[1] = {VideoCodec::Hevc, 8192, 8192};
        probe.codecCount = 2;
    }
    return probe;
}

void testVendorMappingAndVersionChecks() {
    TEST("PCI vendor IDs map to each vendor's native encoder backend");
    EXPECT(nativeBackendForVendor(PCI_VENDOR_NVIDIA) == WinEncoderBackend::Nvenc);
    EXPECT(nativeBackendForVendor(PCI_VENDOR_AMD) == WinEncoderBackend::Amf);
    EXPECT(nativeBackendForVendor(PCI_VENDOR_INTEL) == WinEncoderBackend::OneVpl);
    EXPECT(nativeBackendForVendor(PCI_VENDOR_QUALCOMM_A) == WinEncoderBackend::MftHardware);
    EXPECT(nativeBackendForVendor(PCI_VENDOR_QUALCOMM_B) == WinEncoderBackend::MftHardware);
    EXPECT(nativeBackendForVendor(PCI_VENDOR_MICROSOFT) == WinEncoderBackend::None);

    TEST("UMD quad-part version formats as dotted four-part Windows driver version");
    const uint64_t umd =
        (uint64_t{32} << 48U) | (uint64_t{0} << 32U) | (uint64_t{15} << 16U) | 6094U;
    EXPECT_EQ(formatUmdVersion(umd), std::string("32.0.15.6094"));

    TEST("NVENC API minimum check requires 11.1 or newer");
    EXPECT(!isNvencApiNewEnough((11U << 4U) | 0U));
    EXPECT(isNvencApiNewEnough((11U << 4U) | 1U));
    EXPECT(isNvencApiNewEnough((12U << 4U) | 2U));

    TEST("AMF runtime version formatting and minimum check");
    const uint64_t oldAmf =
        (uint64_t{1} << 48U) | (uint64_t{4} << 32U) | (uint64_t{20} << 16U) | 0U;
    const uint64_t okAmf = (uint64_t{1} << 48U) | (uint64_t{4} << 32U) | (uint64_t{36} << 16U) | 0U;
    EXPECT_EQ(formatAmfVersion(oldAmf), std::string("1.4.20.0"));
    EXPECT(!isAmfVersionNewEnough(oldAmf));
    EXPECT(isAmfVersionNewEnough(okAmf));
}

void testDisplayAndShaderPreconditions() {
    TEST("no display on returns NoDisplay before looking at encoders");
    WinEncoderChoiceInput input;
    input.displayPresent = false;
    input.shadersCompiled = true;
    const WinEncoderChoice noDisplay = chooseWindowsEncoder(input);
    EXPECT(noDisplay.reason == PictureReason::NoDisplay);
    EXPECT(noDisplay.backend == WinEncoderBackend::None);

    TEST("shader compile failure returns GraphicsFailed with compiler detail");
    input.displayPresent = true;
    input.shadersCompiled = false;
    input.shaderError = "HLSL error X3004";
    input.shaderErrorCode = -2147467259;
    const WinEncoderChoice shaderFail = chooseWindowsEncoder(input);
    EXPECT(shaderFail.reason == PictureReason::GraphicsFailed);
    EXPECT_EQ(shaderFail.detail, std::string("HLSL error X3004"));
    EXPECT_EQ(shaderFail.code, int64_t{-2147467259});
}

void testDisplayOwnerNativeVendorPriority() {
    TEST("NVIDIA display owner picks NVENC over MFT and other adapters");
    WinEncoderChoiceInput input;
    input.displayPresent = true;
    input.shadersCompiled = true;
    input.displayAdapter = {PCI_VENDOR_NVIDIA,         0x2684,         100,  0,
                            "NVIDIA GeForce RTX 4090", "32.0.15.6094", true, false};
    input.probes.push_back(
        makeReadyProbe(WinEncoderBackend::MftHardware, 100, "NVIDIA GeForce RTX 4090"));
    input.probes.push_back(
        makeReadyProbe(WinEncoderBackend::Nvenc, 100, "NVIDIA GeForce RTX 4090"));
    input.probes.push_back(
        makeReadyProbe(WinEncoderBackend::MftSoftware, 0, "Microsoft H.264", false));
    const WinEncoderChoice choice = chooseWindowsEncoder(input);
    EXPECT(choice.reason == PictureReason::None);
    EXPECT(choice.backend == WinEncoderBackend::Nvenc);
    EXPECT(!choice.isSoftware);
    EXPECT(!choice.crossAdapter);
    EXPECT_EQ(choice.encoderName, std::string("NVIDIA GeForce RTX 4090 (NVENC)"));
    EXPECT_EQ(choice.encoderCount, uint8_t{2});

    TEST("AMD display owner picks AMF even when an Intel iGPU also exists");
    WinEncoderChoiceInput amdInput;
    amdInput.displayPresent = true;
    amdInput.shadersCompiled = true;
    amdInput.displayAdapter = {PCI_VENDOR_AMD,           0x744C,          200,  0,
                               "AMD Radeon RX 7900 XTX", "31.0.24002.92", true, false};
    amdInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::OneVpl, 300, "Intel UHD Graphics 770"));
    amdInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::Amf, 200, "AMD Radeon RX 7900 XTX"));
    const WinEncoderChoice amdChoice = chooseWindowsEncoder(amdInput);
    EXPECT(amdChoice.reason == PictureReason::None);
    EXPECT(amdChoice.backend == WinEncoderBackend::Amf);
    EXPECT(!amdChoice.crossAdapter);
    EXPECT_EQ(amdChoice.encoderName, std::string("AMD Radeon RX 7900 XTX (AMF)"));

    TEST("Intel display owner picks oneVPL even when discrete NVIDIA is present (zero-copy)");
    WinEncoderChoiceInput intelInput;
    intelInput.displayPresent = true;
    intelInput.shadersCompiled = true;
    intelInput.displayAdapter = {PCI_VENDOR_INTEL, 0x56A0,          300,  0,
                                 "Intel Arc A770", "31.0.101.5590", true, false};
    intelInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::Nvenc, 400, "NVIDIA GeForce RTX 4070"));
    intelInput.probes.push_back(makeReadyProbe(WinEncoderBackend::OneVpl, 300, "Intel Arc A770"));
    const WinEncoderChoice intelChoice = chooseWindowsEncoder(intelInput);
    EXPECT(intelChoice.reason == PictureReason::None);
    EXPECT(intelChoice.backend == WinEncoderBackend::OneVpl);
    EXPECT(!intelChoice.crossAdapter);
    EXPECT_EQ(intelChoice.encoderName, std::string("Intel Arc A770 (Quick Sync)"));

    TEST("Qualcomm Adreno display owner picks Hardware MFT");
    WinEncoderChoiceInput qcomInput;
    qcomInput.displayPresent = true;
    qcomInput.shadersCompiled = true;
    qcomInput.displayAdapter = {PCI_VENDOR_QUALCOMM_A,   0x3633,      500,  0,
                                "Qualcomm Adreno X1-85", "31.0.82.0", true, false};
    qcomInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::MftHardware, 500, "Qualcomm Adreno X1-85"));
    const WinEncoderChoice qcomChoice = chooseWindowsEncoder(qcomInput);
    EXPECT(qcomChoice.reason == PictureReason::None);
    EXPECT(qcomChoice.backend == WinEncoderBackend::MftHardware);
    EXPECT(!qcomChoice.isSoftware);
    EXPECT(!qcomChoice.crossAdapter);
    EXPECT_EQ(qcomChoice.encoderName, std::string("Qualcomm Adreno X1-85 (Media Foundation)"));
}

void testCrossAdapterAndSoftwareFallbacks() {
    TEST("when display adapter has no HW encoder, another adapter's HW encoder is used");
    WinEncoderChoiceInput crossInput;
    crossInput.displayPresent = true;
    crossInput.shadersCompiled = true;
    crossInput.displayAdapter = {PCI_VENDOR_MICROSOFT,      0x008C, 10,   0,
                                 "Microsoft Basic Display", "",     true, true};
    crossInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::Nvenc, 20, "NVIDIA GeForce RTX 4060"));
    crossInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::MftSoftware, 0, "Software", false));
    const WinEncoderChoice crossChoice = chooseWindowsEncoder(crossInput);
    EXPECT(crossChoice.reason == PictureReason::None);
    EXPECT(crossChoice.backend == WinEncoderBackend::Nvenc);
    EXPECT(crossChoice.crossAdapter);
    EXPECT(!crossChoice.isSoftware);
    EXPECT_EQ(crossChoice.adapterLuidLow, 20U);

    TEST("when no HW encoder exists, built-in Windows Software H.264 MFT is chosen calmly");
    WinEncoderChoiceInput swInput;
    swInput.displayPresent = true;
    swInput.shadersCompiled = true;
    swInput.displayAdapter = {PCI_VENDOR_MICROSOFT,      0x008C, 10,   0,
                              "Microsoft Basic Display", "",     true, true};
    swInput.probes.push_back(
        makeReadyProbe(WinEncoderBackend::MftSoftware, 0, "Microsoft H.264", false));
    const WinEncoderChoice swChoice = chooseWindowsEncoder(swInput);
    EXPECT(swChoice.reason == PictureReason::None);
    EXPECT(swChoice.backend == WinEncoderBackend::MftSoftware);
    EXPECT(swChoice.isSoftware);
    EXPECT_EQ(swChoice.encoderName, std::string("Software encoding"));
    EXPECT_EQ(swChoice.encoderCount, uint8_t{1});
    EXPECT(swChoice.encoders[0].codec == VideoCodec::H264);

    TEST("driver too old without any fallback reports GraphicsFailed with driver detail");
    WinEncoderChoiceInput oldDriver;
    oldDriver.displayPresent = true;
    oldDriver.shadersCompiled = true;
    oldDriver.displayAdapter = {PCI_VENDOR_NVIDIA,         0x2684,          100,  0,
                                "NVIDIA GeForce RTX 3080", "27.21.14.6647", true, false};
    WinEncoderProbeResult failedNvenc;
    failedNvenc.backend = WinEncoderBackend::Nvenc;
    failedNvenc.status = WinProbeStatus::DriverTooOld;
    failedNvenc.adapterLuidLow = 100;
    failedNvenc.detail = "NVIDIA driver 27.21.14.6647 is too old for NVENC 11.1";
    failedNvenc.code = 10;
    oldDriver.probes.push_back(failedNvenc);
    const WinEncoderChoice oldChoice = chooseWindowsEncoder(oldDriver);
    EXPECT(oldChoice.reason == PictureReason::GraphicsFailed);
    EXPECT(oldChoice.detail.find("too old") != std::string::npos);

    TEST("no hardware and no software encoder returns NoEncoder, never NotOnThisSystem");
    WinEncoderChoiceInput noneInput;
    noneInput.displayPresent = true;
    noneInput.shadersCompiled = true;
    noneInput.displayAdapter = {PCI_VENDOR_MICROSOFT,      0x008C, 10,   0,
                                "Microsoft Basic Display", "",     true, true};
    const WinEncoderChoice noneChoice = chooseWindowsEncoder(noneInput);
    EXPECT(noneChoice.reason == PictureReason::NoEncoder);
}

void testDxgiRecoveryStateMachine() {
    TEST("access lost triggers reacquire with bounded exponential backoff and resets on frame");
    DxgiRecoveryState state;
    const DxgiRecoveryDecision d1 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT(d1.action == DxgiActionKind::ReacquireDuplication);
    EXPECT_EQ(d1.backoffMs, 50U);
    EXPECT(!d1.blockedChanged);

    const DxgiRecoveryDecision d2 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT_EQ(d2.backoffMs, 100U);
    const DxgiRecoveryDecision d3 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT_EQ(d3.backoffMs, 200U);
    const DxgiRecoveryDecision d4 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT_EQ(d4.backoffMs, 400U);
    const DxgiRecoveryDecision d5 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT_EQ(d5.backoffMs, 800U);
    const DxgiRecoveryDecision d6 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT_EQ(d6.backoffMs, 1000U);
    const DxgiRecoveryDecision d7 = state.onEvent(DxgiEvent::AccessLost);
    EXPECT_EQ(d7.backoffMs, 1000U);

    const DxgiRecoveryDecision ok = state.onEvent(DxgiEvent::FrameAcquired);
    EXPECT(ok.action == DxgiActionKind::Continue);
    EXPECT_EQ(state.consecutiveFailures(), 0U);

    TEST("UAC / secure desktop / lock screen sets blocked true and never fails the stream");
    const DxgiRecoveryDecision lock1 = state.onEvent(DxgiEvent::AccessDeniedSecureDesktop);
    EXPECT(lock1.action == DxgiActionKind::ReacquireDuplication);
    EXPECT(lock1.blockedChanged);
    EXPECT(lock1.blocked);
    EXPECT(state.blocked());

    const DxgiRecoveryDecision lock2 = state.onEvent(DxgiEvent::SessionDisconnected);
    EXPECT(lock2.action == DxgiActionKind::ReacquireDuplication);
    EXPECT(!lock2.blockedChanged);
    EXPECT(lock2.blocked);

    const DxgiRecoveryDecision unlock = state.onEvent(DxgiEvent::FrameAcquired);
    EXPECT(unlock.action == DxgiActionKind::Continue);
    EXPECT(unlock.blockedChanged);
    EXPECT(!unlock.blocked);
    EXPECT(!state.blocked());

    TEST("mode or rotation change triggers reacquire and signals supportChanged");
    const DxgiRecoveryDecision mode = state.onEvent(DxgiEvent::ModeOrRotationChanged);
    EXPECT(mode.action == DxgiActionKind::ReacquireDuplication);
    EXPECT(mode.supportChanged);

    TEST("device removed recreates device up to bounded limit then fails capture");
    DxgiRecoveryState devState;
    for (uint32_t i = 0; i < DxgiRecoveryState::MAX_DEVICE_REMOVED_RETRIES; i++) {
        const DxgiRecoveryDecision dec = devState.onEvent(DxgiEvent::DeviceRemoved);
        EXPECT(dec.action == DxgiActionKind::RecreateDevice);
        EXPECT(dec.supportChanged);
    }
    const DxgiRecoveryDecision gaveUp = devState.onEvent(DxgiEvent::DeviceRemoved);
    EXPECT(gaveUp.action == DxgiActionKind::FailCapture);

    TEST("unsupported DXGI desktop duplication requests WGC fallback");
    DxgiRecoveryState wgcState;
    const DxgiRecoveryDecision fb = wgcState.onEvent(DxgiEvent::UnsupportedFallbackWgc);
    EXPECT(fb.action == DxgiActionKind::SwitchToWgc);
}

void testFrameZeroOrderPreservedBeforeFirstFrame() {
    TEST("initial Keyframe order stays queued in PictureOrders until Frame 0 is converted");
    PictureOrders orders;
    PictureOrder opening;
    opening.kind = PictureOrderKind::Keyframe;
    opening.frame = 1U;
    opening.refFrame = 0U;
    opening.bitsPerSecond = 8'000'000ULL;
    opening.maxBytes = 1'000'000U;
    EXPECT(orders.offer(opening));

    // Before Frame 0 is captured (hasConvertedFrame == false), the pipeline must NOT
    // call take(false), because Keyframe has madeAtOnce == true and would be consumed.
    bool hasConvertedFrame = false;
    bool fresh = false;
    for (int tick = 0; tick < 5; ++tick) {
        if (hasConvertedFrame) { EXPECT(false); }
        EXPECT(!orders.out());
    }

    // Once Frame 0 arrives, taking the order succeeds and returns the intact Keyframe order.
    hasConvertedFrame = true;
    fresh = true;
    const std::optional<PictureOrder> taken = hasConvertedFrame ? orders.take(fresh) : std::nullopt;
    EXPECT(taken.has_value());
    if (taken) {
        EXPECT(taken->kind == PictureOrderKind::Keyframe);
        EXPECT_EQ(taken->frame, 1U);
    }
    EXPECT(orders.out());
}

} // namespace

int main() {
    return satellite::test::runMain("test_win_picture_policy", [] {
        testVendorMappingAndVersionChecks();
        testDisplayAndShaderPreconditions();
        testDisplayOwnerNativeVendorPriority();
        testCrossAdapterAndSoftwareFallbacks();
        testDxgiRecoveryStateMachine();
        testFrameZeroOrderPreservedBeforeFirstFrame();
    });
}
