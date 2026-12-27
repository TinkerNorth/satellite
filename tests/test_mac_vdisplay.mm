// SPDX-License-Identifier: LGPL-3.0-or-later
// Real macOS D-95 virtual display, topology enumeration, 10-bit HDR10
// VideoToolbox Main10 encoding, and CoreAudio CATapMutedWhenTapped tests.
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

void testRuntimeVirtualDisplayProbeAndLifecycle() {
    TEST("macOS runtime CGVirtualDisplay probe checks classes/selectors without private link deps");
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
    if (ver.atLeast(15U, 0U) && probe.allRequiredSelectorsPresent) {
        EXPECT(info.id == VirtualDisplayDriverId::CgVirtualDisplay);
        EXPECT(info.installed);
        EXPECT(!info.inDriverEncode);
        EXPECT(info.maxRefreshHz >= 60U);

        VirtualDisplayStartSpec spec;
        spec.strategy = DisplayStrategy::VirtualCapture;
        spec.mode.width = 1920U;
        spec.mode.height = 1080U;
        spec.mode.streamFps = 60U;
        spec.mode.virtualRefreshHz = 60U;
        spec.mode.hdr10 = false;
        spec.clientIdentitySlot = 3U;
        spec.clientSerial = vdisplayEdidSerial(3U);

        std::string err;
        const VirtualDisplayState started = port.startVirtualDisplay(spec, err);
        std::cout << "  CGVirtualDisplay start: active=" << started.active
                  << " id=" << started.displayId << " err='" << err << "'\n";
        if (started.active) {
            EXPECT(started.driverId == VirtualDisplayDriverId::CgVirtualDisplay);
            EXPECT(started.displayId.starts_with("disp:"));
            EXPECT_EQ(started.width, 1920U);
            EXPECT_EQ(started.height, 1080U);
            EXPECT(port.activeDisplayId() != 0U);
            EXPECT(port.isOwnVirtualDisplay(port.activeDisplayId()));
            EXPECT(port.currentState().active);
        }
        port.stopVirtualDisplay();
        EXPECT_EQ(port.activeDisplayId(), 0U);
        EXPECT(!port.currentState().active);
    } else {
        EXPECT(!info.installed);
    }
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
            testRuntimeVirtualDisplayProbeAndLifecycle();
            testDisplayTopologyEnumerationAndHonestBlanking();
            testMacSoundTapMuteBehaviorStrategy();
            testVideoToolboxHdr10Main10PatternEncode();
        }
    });
}
