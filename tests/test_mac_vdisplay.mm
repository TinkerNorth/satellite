// SPDX-License-Identifier: LGPL-3.0-or-later
// The macOS virtual display port over stand-ins for CoreGraphics' classes, and on the real thing:
// topology enumeration, 10-bit HDR10 VideoToolbox Main10 encoding, and CoreAudio
// CATapMutedWhenTapped tests.
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "adapters/screen/mac_bitstream.h"
#include "core/bits.h"
#include "core/screen/bitstream_vui.h"
#include "core/screen/stream_headers.h"
#include "platform/macos/screen/mac_display_topology.h"
#include "platform/macos/screen/mac_picture_port.h"
#include "platform/macos/screen/mac_sound_port.h"
#include "platform/macos/screen/mac_vdisplay.h"
#include "fake_mac_displays.h"
#include "test_env.h"
#include "test_util.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

class SingleFrameSink final : public IPictureSink {
  public:
    struct Frame {
        bool gotPicture = false;
        bool failed = false;
        bool hdr10 = false;
        uint32_t encodeUs = 0U;
        uint32_t captureWaitUs = 0U;
        std::vector<uint8_t> annexB;
    };

    std::optional<Frame> ask(IPicturePort& port, const PictureOrder& order) {
        {
            const std::lock_guard<std::mutex> lk(mtx_);
            order_ = order;
            result_.reset();
        }
        port.orderChanged();
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait_for(lk, std::chrono::seconds(30), [this] { return result_.has_value(); });
        return result_;
    }

    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override {
        const std::lock_guard<std::mutex> lk(mtx_);
        if (!order_ || (!fresh && !madeAtOnce(order_->kind))) return std::nullopt;
        return std::exchange(order_, std::nullopt);
    }

    void onPicture(const EncodedPicture& pic) noexcept override {
        Frame f;
        f.gotPicture = true;
        f.hdr10 = pic.hdr10;
        f.encodeUs = pic.encodeUs;
        f.captureWaitUs = pic.captureWaitUs;
        try {
            f.annexB.assign(pic.annexB.begin(), pic.annexB.end());
        } catch (...) { f.failed = true; }
        deliver(std::move(f));
    }

    void onCannot() noexcept override { deliver(Frame{false, true, false, 0U, 0U, {}}); }
    void onLeftOut() noexcept override {}
    void onBlocked(bool /*blocked*/) noexcept override {}
    void onFailed(PictureStage /*stage*/, int64_t /*code*/) noexcept override {
        deliver(Frame{false, true, false, 0U, 0U, {}});
    }

  private:
    void deliver(Frame f) {
        {
            const std::lock_guard<std::mutex> lk(mtx_);
            result_ = std::move(f);
        }
        cv_.notify_all();
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::optional<PictureOrder> order_;
    std::optional<Frame> result_;
};

bool canAddMonitors() { return currentMacOsVersion().atLeast(15U, 0U); }

VirtualDisplayStartSpec fullHd() {
    VirtualDisplayStartSpec spec;
    spec.strategy = DisplayStrategy::VirtualCapture;
    spec.mode.width = 1920U;
    spec.mode.height = 1080U;
    spec.mode.streamFps = 60U;
    spec.mode.virtualRefreshHz = 60U;
    spec.clientIdentitySlot = 3U;
    spec.clientSerial = vdisplayEdidSerial(3U);
    return spec;
}

void testProbe() {
    TEST("the probe reads what this macOS has for an added monitor, and adds none");
    const MacOsVersion ver = currentMacOsVersion();
    EXPECT(ver.major >= 11U);

    const MacEncoderProbe encProbe = probeMacVideoEncoders(MacEncoderMode::HardwarePreferred);
    const MacVirtualDisplayProbe probe =
        probeMacVirtualDisplayRuntime(encProbe.hasHevcMain10Hardware);
    std::cout << "  macOS " << ver.major << "." << ver.minor << "." << ver.patch
              << " appleSilicon=" << probe.appleSilicon
              << " cgvdClass=" << probe.hasCgVirtualDisplayClass
              << " allSelectors=" << probe.allRequiredSelectorsPresent
              << " maxHz=" << probe.maxWindowServerRefreshHz << "\n";

    MacVirtualDisplayPort port;
    const VirtualDisplayDriverInfo info = port.probeDriver();
    EXPECT_EQ(info.installed, canAddMonitors() && probe.allRequiredSelectorsPresent);
    if (!info.installed) return;
    EXPECT(info.id == VirtualDisplayDriverId::CgVirtualDisplay);
    EXPECT(!info.inDriverEncode);
    EXPECT(info.maxRefreshHz >= 60U);
}

void testOlderMacOs() {
    TEST("an older macOS is asked for no monitor");
    const satellite::test::FakeMacDisplays displays;
    MacVirtualDisplayPort port;
    std::string err;
    EXPECT(!port.startVirtualDisplay(fullHd(), err).active);
    EXPECT(displays.display == nil && !err.empty());
}

void testMonitorIsAddedAndTakenAway() {
    TEST("a monitor of the client's size is added, with the client's identity");
    satellite::test::FakeMacDisplays displays;
    MacVirtualDisplayPort port;
    std::string err;
    const VirtualDisplayState started = port.startVirtualDisplay(fullHd(), err);
    EXPECT_TELLING(started.active, err);
    EXPECT(started.driverId == VirtualDisplayDriverId::CgVirtualDisplay);
    EXPECT_EQ(started.displayId, formatMacDisplayId(displays.displayId));
    EXPECT_EQ(started.width, 1920U);
    EXPECT_EQ(started.height, 1080U);
    EXPECT_EQ(started.refreshHz, 60U);
    EXPECT(port.isOwnVirtualDisplay(displays.displayId));
    EXPECT(!port.isOwnVirtualDisplay(displays.displayId + 1U));
    @autoreleasepool {
        FakeDisplay* const display = displays.display;
        EXPECT_EQ(display.descriptor.serialNum, vdisplayEdidSerial(3U));
        EXPECT_EQ(display.descriptor.productID, uint32_t{vdisplayEdidProductId(3U)});
        EXPECT(display.descriptor.redPrimary.x == 0.640); // BT.709
        EXPECT_EQ(display.settings.modes.firstObject.width, 1920U);
        EXPECT(display.settings.modes.firstObject.refreshRate == 60.0);

        TEST("another size is taken in place, up to the largest the monitor was made for");
        VirtualDisplayStartSpec spec = fullHd();
        spec.mode.width = 1280U;
        spec.mode.height = 720U;
        EXPECT_TELLING(port.updateVirtualDisplayMode(spec, err), err);
        EXPECT(displays.display == display);
        EXPECT_EQ(display.settings.modes.firstObject.width, 1280U);
        spec.mode.width = 7680U;
        spec.mode.height = 4320U;
        EXPECT(!port.updateVirtualDisplayMode(spec, err) && !err.empty());
        EXPECT_EQ(port.currentState().width, 1280U);

        TEST("it is gone for the port when the system takes it away");
        display.descriptor.terminationHandler(nil, nil);
        EXPECT_EQ(port.activeDisplayId(), 0U);
        EXPECT(!port.currentState().active);
        EXPECT(!port.updateVirtualDisplayMode(fullHd(), err) && !err.empty());
    }

    TEST("a stop lets go of it");
    port.stopVirtualDisplay();
    EXPECT(displays.display == nil);
}

void testHdrNeedsAnotherMonitor() {
    TEST("the colours of a monitor are fixed: HDR needs another one, with BT.2020's");
    satellite::test::FakeMacDisplays displays;
    MacVirtualDisplayPort port;
    std::string err;
    EXPECT(port.startVirtualDisplay(fullHd(), err).active);
    VirtualDisplayStartSpec hdr = fullHd();
    hdr.mode.hdr10 = true;
    EXPECT(!port.updateVirtualDisplayMode(hdr, err) && !err.empty());
    EXPECT(port.startVirtualDisplay(hdr, err).hdr10);
    @autoreleasepool {
        EXPECT(displays.display.descriptor.redPrimary.x == 0.708);
    }
}

void testWhatTheSystemRefuses() {
    TEST("what the system refuses is said, and no monitor is left");
    satellite::test::FakeMacDisplays displays;
    MacVirtualDisplayPort port;
    const auto expectRefusal = [&](const char* because) {
        std::string err;
        EXPECT(!port.startVirtualDisplay(fullHd(), err).active);
        EXPECT_TELLING(err.find(because) != std::string::npos, err);
        EXPECT_EQ(port.activeDisplayId(), 0U);
        EXPECT(displays.display == nil);
    };
    displays.isMade = false;
    expectRefusal("initWithDescriptor");
    displays.isMade = true;
    displays.takesSettings = false;
    expectRefusal("applySettings");
    displays.takesSettings = true;
    displays.displayId = kCGNullDirectDisplay;
    expectRefusal("CGDirectDisplayID");
}

void testRealMonitor() {
    TEST("CI: this macOS adds a real monitor");
    if (!satellite::test::environmentValue("SATELLITE_TEST_REAL_DISPLAY")) {
        std::cout << "  NOTE: only CI asks for a real monitor (SATELLITE_TEST_REAL_DISPLAY)\n";
        return;
    }
    MacVirtualDisplayPort port;
    std::string err;
    const VirtualDisplayState started = port.startVirtualDisplay(fullHd(), err);
    std::cout << "  CGVirtualDisplay start: active=" << started.active
              << " id=" << started.displayId << " err='" << err << "'\n";
    EXPECT_TELLING(started.active, err);
    EXPECT(started.displayId.starts_with("disp:"));
    EXPECT(port.isOwnVirtualDisplay(port.activeDisplayId()));
    port.stopVirtualDisplay();
    EXPECT_EQ(port.activeDisplayId(), 0U);
}

void testDisplayTopologyEnumerationAndHonestBlanking() {
    TEST("MacDisplayTopologyPort enumerates displays with privacy-safe labels and never blanks");
    auto vd = std::make_shared<MacVirtualDisplayPort>();
    MacDisplayTopologyPort topo(vd);

    EXPECT(!topo.supportsBlankingPhysical());
    EXPECT(!topo.physicalMonitorsBlanked());
    std::string err;
    EXPECT(!topo.blankPhysicalMonitors("disp:00000001", err));
    EXPECT(!err.empty());
    EXPECT(topo.restorePhysicalMonitors(err));
    EXPECT(topo.recoverFromDirtyJournalOnStartup(err));

    const std::vector<DisplayDescriptor> displays = topo.listDisplays();
    std::cout << "  enumerated macOS displays: " << displays.size() << "\n";
    for (size_t i = 0U; i < displays.size(); ++i) {
        const DisplayDescriptor& d = displays[i];
        EXPECT(d.id.starts_with("disp:"));
        EXPECT_EQ(d.id.size(), size_t{13});
        EXPECT_EQ(d.label, "Display " + std::to_string(i + 1U));
        EXPECT(!d.friendlyName.empty());
        EXPECT(d.width >= 2U && (d.width % 2U) == 0U);
        EXPECT(d.height >= 2U && (d.height % 2U) == 0U);
        EXPECT(d.refreshHz >= 1U);
        const std::optional<uint32_t> resolved = findMacDisplayByOpaqueId(d.id);
        EXPECT(resolved.has_value());
    }
    EXPECT(!findMacDisplayByOpaqueId("disp:ffffffff").has_value());
    EXPECT(!findMacDisplayByOpaqueId("").has_value());
}

void testMacSoundTapMuteBehaviorStrategy() {
    TEST("MacSoundPort strategy selects CATapMutedWhenTapped for auto/virtual_sink and "
         "CATapUnmuted for loopback_shared");
    const MacOsVersion ver = currentMacOsVersion();
    const MacAudioStrategyDecision autoDec = resolveMacSoundStrategy(SoundStrategy::Auto, true);
    const MacAudioStrategyDecision virtDec =
        resolveMacSoundStrategy(SoundStrategy::VirtualSink, true);
    const MacAudioStrategyDecision sharedDec =
        resolveMacSoundStrategy(SoundStrategy::LoopbackShared, true);

    if (ver.atLeast(14U, 2U)) {
        EXPECT(autoDec.supported && autoDec.available);
        EXPECT(autoDec.active == SoundStrategy::VirtualSink);
        EXPECT(autoDec.tapBehavior == MacAudioTapBehavior::MutedWhenTapped);
        EXPECT_EQ(std::string(macAudioTapBehaviorName(autoDec.tapBehavior)),
                  std::string("CATapMutedWhenTapped"));

        EXPECT(virtDec.active == SoundStrategy::VirtualSink);
        EXPECT(virtDec.tapBehavior == MacAudioTapBehavior::MutedWhenTapped);

        EXPECT(sharedDec.active == SoundStrategy::LoopbackShared);
        EXPECT(sharedDec.tapBehavior == MacAudioTapBehavior::Unmuted);
        EXPECT_EQ(std::string(macAudioTapBehaviorName(sharedDec.tapBehavior)),
                  std::string("CATapUnmuted"));
    }

    MacSoundPort sound;
    const SoundSupport sup = sound.support();
    if (ver.atLeast(14U, 2U)) {
        EXPECT(sup.virtualSinkSupported);
        EXPECT(!sup.muteBreaksLoopback);
        EXPECT_EQ(sup.periodMs, 5.0);
        if (sup.reason == SoundReason::None) { EXPECT(sup.virtualSinkAvailable); }
    }
}

void testVideoToolboxHdr10Main10PatternEncode() {
    TEST("MacPicturePort Pattern mode encodes 10-bit P010 HEVC Main10 with BT.2020 PQ VUI + "
         "SEI 137/144");
    const MacEncoderProbe probe = probeMacVideoEncoders(MacEncoderMode::HardwarePreferred);
    if (!probe.hasHevcHardware) {
        std::cout << "  NOTE: no HW HEVC VideoToolbox encoder on this host; skipping live HDR10 "
                     "encode check\n";
        return;
    }

    MacPicturePort port(MacPictureSource::Pattern, MacEncoderMode::HardwarePreferred);
    const PictureSupport sup = port.support();
    EXPECT(sup.reason == PictureReason::None);
    EXPECT(!sup.blankPhysicalSupported);
    EXPECT(!sup.physicalMonitorsBlanked);
    if (isAppleSiliconMac()) { EXPECT(sup.hdr10Supported); }

    PictureStart cfg;
    cfg.video.codec = VideoCodec::Hevc;
    cfg.video.width = 1280U;
    cfg.video.height = 720U;
    cfg.video.fps = 60U;
    cfg.video.hdr10 = true;
    cfg.video.bitDepth = 10U;
    cfg.bitsPerSecond = 16'000'000ULL;
    cfg.maxFrameBytes = 2'000'000U;
    cfg.hdrMode = HdrMode::Hdr10;

    SingleFrameSink sink;
    const PictureStartResult started = port.start(cfg, sink);
    EXPECT_TELLING(started.started, started.detail << " code=" << started.code);
    if (!started.started) return;

    PictureOrder kf;
    kf.kind = PictureOrderKind::Keyframe;
    kf.frame = 1U;
    kf.refFrame = 0U;
    kf.targetBytes = 80'000U;
    kf.maxBytes = 2'000'000U;
    kf.bitsPerSecond = 16'000'000ULL;

    const auto ans = sink.ask(port, kf);
    port.stop();

    EXPECT(ans.has_value() && ans->gotPicture && !ans->failed && !ans->annexB.empty());
    if (!ans || !ans->gotPicture) return;

    EXPECT(ans->hdr10);
    EXPECT_EQ(std::string(reorderingName(whatReordering(VideoCodec::Hevc, ans->annexB))),
              std::string(reorderingName(Reordering::SaysNone)));
    EXPECT(isValidAnnexBAccessUnit(VideoCodec::Hevc, ans->annexB, true));

    bool foundSps = false;
    bool foundPrefixSei = false;
    HevcSpsInfo spsInfo{};
    const std::vector<NalSlice> nals = splitAnnexBNals(ans->annexB);
    for (const NalSlice& slice : nals) {
        const std::span<const uint8_t> nal(ans->annexB.data() + slice.payloadOffset,
                                           slice.payloadSize);
        if (nal.size() < 2U) continue;
        const auto nalType = static_cast<uint8_t>((satellite::bits::u32(nal[0]) >> 1U) & 0x3FU);
        if (nalType == HEVC_NAL_SPS) {
            foundSps = inspectHevcSps(nal, spsInfo);
        } else if (nalType == HEVC_NAL_PREFIX_SEI) {
            foundPrefixSei = true;
        }
    }

    EXPECT(foundSps);
    EXPECT(foundPrefixSei);
    if (foundSps) {
        EXPECT_EQ(spsInfo.maxNumReorderPics, 0U);
        EXPECT(spsInfo.vuiPresent);
        EXPECT(spsInfo.colourDescriptionPresent);
        EXPECT(!spsInfo.videoFullRange);
        EXPECT_EQ(spsInfo.colourPrimaries, VUI_COLOUR_BT2020_PRIMARIES);
        EXPECT_EQ(spsInfo.transferCharacteristics, VUI_TRANSFER_PQ_ST2084);
        EXPECT_EQ(spsInfo.matrixCoefficients, VUI_MATRIX_BT2020_NCL);
        std::cout << "  VideoToolbox HEVC Main10 keyframe: bytes=" << ans->annexB.size()
                  << " bitDepth=" << spsInfo.bitDepthLuma
                  << " profileIdc=" << static_cast<uint32_t>(spsInfo.generalProfileIdc)
                  << " encodeUs=" << ans->encodeUs << "\n";
        EXPECT_EQ(spsInfo.bitDepthLuma, 10U);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_mac_vdisplay", [] {
        @autoreleasepool {
            testProbe();
            if (canAddMonitors()) {
                testMonitorIsAddedAndTakenAway();
                if (isAppleSiliconMac()) testHdrNeedsAnotherMonitor();
                testWhatTheSystemRefuses();
            } else {
                testOlderMacOs();
            }
            testRealMonitor();
            testDisplayTopologyEnumerationAndHonestBlanking();
            testMacSoundTapMuteBehaviorStrategy();
            testVideoToolboxHdr10Main10PatternEncode();
        }
    });
}
