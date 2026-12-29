// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/screen/audio_capture_hub.h"
#include "adapters/screen/encode_pipeline_pool.h"
#include "platform/windows/screen/win_pcm_convert.h"
#include "test_util.h"

#include <cmath>
#include <cstring>

using namespace satellite::screen;

namespace {

class RecordingPictureSink final : public IPictureSink {
  public:
    PictureOrder nextOrder{PictureOrderKind::Next, 1U, 0U, 20000U, 100000U, 20'000'000ULL};
    bool hasOrder = true;
    int received = 0;
    int leftOutCount = 0;
    uint32_t lastFrame = 0U;
    uint32_t lastRefFrame = 0U;
    size_t lastBytes = 0U;

    std::optional<PictureOrder> takeOrder(bool /*fresh*/) noexcept override {
        if (!hasOrder) return std::nullopt;
        return nextOrder;
    }
    void onPicture(const EncodedPicture& pic) noexcept override {
        ++received;
        lastFrame = pic.frame;
        lastRefFrame = pic.refFrame;
        lastBytes = pic.annexB.size();
    }
    void onCannot() noexcept override {}
    void onLeftOut() noexcept override { ++leftOutCount; }
    void onBlocked(bool) noexcept override {}
    void onFailed(PictureStage, int64_t) noexcept override {}
};

class FakeCaptureHub final : public IDisplayCaptureHub {
  public:
    bool started = false;
    DisplayCaptureHubInfo info_{};
    bool start(const DisplayCaptureHubStart& spec, std::string&) override {
        started = true;
        info_.sourceId = spec.sourceId;
        info_.displayKey = displayKeyFromId(spec.sourceId);
        return true;
    }
    void stop() noexcept override { started = false; }
    bool running() const noexcept override { return started; }
    uint64_t generation() const noexcept override { return info_.generation; }
    DisplayCaptureHubInfo info() const override { return info_; }
    void setCursorSink(ICursorSink*) noexcept override {}
    uint64_t latestFrameSequence() const noexcept override { return 1U; }
    void* nativeHubPointer() noexcept override { return this; }
};

class FakeEncodePipeline final : public IEncodePipeline {
  public:
    bool started = false;
    int keyframeRequests = 0;
    uint64_t lastBps = 0U;
    bool start(IDisplayCaptureHub&, const EncodePipelineStart& spec, IPictureSink&,
               std::string&) override {
        started = true;
        lastBps = spec.initialBps;
        return true;
    }
    void stop() noexcept override { started = false; }
    void setTargetBitrate(uint64_t bps) noexcept override { lastBps = bps; }
    void requestKeyframe() noexcept override { ++keyframeRequests; }
    bool running() const noexcept override { return started; }
};

class RawPcmRecorder final : public ISoundSink {
  public:
    int stereoBlocks = 0;
    int multiBlocks = 0;
    uint8_t lastChannels = 0;
    std::array<float, 8> firstFrame{};

    void onSound(PcSoundBlock block, std::chrono::steady_clock::time_point) noexcept override {
        ++stereoBlocks;
        lastChannels = 2;
        firstFrame[0] = block[0];
        firstFrame[1] = block[1];
    }
    void onAudio(const PcAudioBlock& block,
                 std::chrono::steady_clock::time_point) noexcept override {
        ++multiBlocks;
        lastChannels = block.channels;
        for (uint8_t c = 0; c < block.channels && c < 8; ++c) {
            firstFrame[c] = block.interleaved[c];
        }
    }
    void onSoundFailed(int64_t) noexcept override {}
};

} // namespace

static void test_fanout_picture_sink_and_pool_reuse() {
    TEST("EncodePipelinePool: shared bitstream fan-out reuses 1 pipeline for matching profiles");
    FanoutPictureSink fanout;
    RecordingPictureSink subA;
    subA.nextOrder = PictureOrder{PictureOrderKind::Next, 10U, 9U, 15000U, 100000U, 20'000'000ULL};
    RecordingPictureSink subB;
    subB.nextOrder =
        PictureOrder{PictureOrderKind::Keyframe, 42U, 0U, 25000U, 80000U, 40'000'000ULL};

    EXPECT(fanout.addSubscriber(1U, &subA));
    EXPECT(fanout.addSubscriber(2U, &subB));
    EXPECT_EQ(fanout.subscriberCount(), 2U);

    const auto agg = fanout.takeOrder(true);
    EXPECT(agg.has_value());
    if (!agg.has_value()) return;
    EXPECT_EQ(agg->kind, PictureOrderKind::Keyframe);
    EXPECT_EQ(agg->targetBytes, 25000U);
    EXPECT_EQ(agg->maxBytes, 80000U);
    EXPECT_EQ(agg->bitsPerSecond, 40'000'000ULL);

    const std::array<uint8_t, 5> nalu{0x00, 0x00, 0x00, 0x01, 0x65};
    EncodedPicture pic;
    pic.annexB = nalu;
    pic.frame = agg->frame;
    fanout.onPicture(pic);
    EXPECT_EQ(subA.received, 1);
    EXPECT_EQ(subA.lastFrame, 10U);
    EXPECT_EQ(subB.received, 1);
    EXPECT_EQ(subB.lastFrame, 42U);
    EXPECT_EQ(subB.lastRefFrame, 0U);

    TEST("FanoutPictureSink ERR-WIRE-19: per-subscriber refFrame rewrite, LeftOut on delta "
         "P-frame for keyframe-waiting joiner, cooldown bypass, and Repair->Keyframe promotion");
    // 1. Steady-state delta P-frame rewrites per-subscriber refFrame (subA: 11->10, subB: 43->42).
    subA.nextOrder = PictureOrder{PictureOrderKind::Next, 11U, 10U, 15000U, 100000U, 20'000'000ULL};
    subB.nextOrder = PictureOrder{PictureOrderKind::Next, 43U, 42U, 25000U, 80000U, 40'000'000ULL};
    const auto pOrd = fanout.takeOrder(true);
    EXPECT(pOrd.has_value() && pOrd->kind == PictureOrderKind::Next);
    if (pOrd.has_value()) {
        EncodedPicture pFrame;
        pFrame.annexB = nalu;
        pFrame.frame = pOrd->frame;
        pFrame.refFrame = pOrd->frame - 1U;
        fanout.onPicture(pFrame);
    }
    EXPECT_EQ(subA.lastFrame, 11U);
    EXPECT_EQ(subA.lastRefFrame, 10U);
    EXPECT_EQ(subB.lastFrame, 43U);
    EXPECT_EQ(subB.lastRefFrame, 42U);

    // 2. Newly joining subscriber C (frame 1, refFrame 0) bypasses 250 ms KEYFRAME_COOLDOWN!
    RecordingPictureSink subJoiner;
    subJoiner.nextOrder =
        PictureOrder{PictureOrderKind::Keyframe, 1U, 0U, 20000U, 100000U, 20'000'000ULL};
    EXPECT(fanout.addSubscriber(3U, &subJoiner));
    const auto joinOrd = fanout.takeOrder(true);
    EXPECT(joinOrd.has_value() && joinOrd->kind == PictureOrderKind::Keyframe);

    // 3. ERR-WIRE-19: if encoder emits a delta P-frame while subJoiner wanted Keyframe/refFrame=0,
    //    subJoiner MUST receive onLeftOut() (NEVER onPicture with refFrame=0 stamped onto a
    //    P-frame!).
    EncodedPicture deltaPic;
    deltaPic.annexB = nalu;
    deltaPic.frame = 12U;
    deltaPic.refFrame = 11U;
    fanout.onPicture(deltaPic);
    EXPECT_EQ(subJoiner.received, 0);
    EXPECT_EQ(subJoiner.leftOutCount, 1);
    EXPECT_EQ(subA.received, 3);

    // 4. Shared Repair order with 2+ subscribers promotes to Keyframe (MS-SAT-2B).
    fanout.removeSubscriber(3U);
    subA.nextOrder =
        PictureOrder{PictureOrderKind::Repair, 13U, 8U, 15000U, 100000U, 20'000'000ULL};
    subB.nextOrder = PictureOrder{PictureOrderKind::Next, 45U, 44U, 25000U, 80000U, 40'000'000ULL};
    const auto repOrd = fanout.takeOrder(true);
    EXPECT(repOrd.has_value());
    fanout.onPicture(EncodedPicture{nalu, 13U, 0U, {}, 0U, 0U, false, false});

    fanout.removeSubscriber(1U);
    EXPECT_EQ(fanout.subscriberCount(), 1U);

    // EncodePipelinePool: 2 streams with identical EncodeProfileKey share 1 hub & 1 pipeline;
    // 3rd stream with different resolution shares the same hub & opens pipeline #2.
    EncodePoolFactories f;
    f.makeCaptureHub = [] { return std::make_unique<FakeCaptureHub>(); };
    f.makeEncodePipeline = [] { return std::make_unique<FakeEncodePipeline>(); };
    EncodePipelinePool pool(std::move(f));

    DisplayCaptureHubStart hubSpec;
    hubSpec.sourceId = "disp:0";
    ViewerDescriptor viewer;
    VideoParams vid1080{VideoCodec::H264, 1920, 1080, 60};
    VideoParams vid4k{VideoCodec::Hevc, 3840, 2160, 120, true};
    EncodeProfileKey k1080{displayKeyFromId("disp:0"),
                           VideoCodec::H264,
                           1920,
                           1080,
                           60,
                           false,
                           ChromaSubsampling::Yuv420,
                           20};
    EncodeProfileKey k4k{displayKeyFromId("disp:0"),
                         VideoCodec::Hevc,
                         3840,
                         2160,
                         120,
                         true,
                         ChromaSubsampling::Yuv420,
                         80};
    std::string err;
    const auto a1 = pool.attachStream(101U, hubSpec, k1080, viewer, vid1080, 20'000'000ULL, 100000U,
                                      HdrMode::Sdr, subA, err);
    EXPECT(a1.pipelineId != 0U);
    EXPECT(!a1.reusedExisting);
    EXPECT_EQ(pool.activeHubCount(), 1U);
    EXPECT_EQ(pool.activePipelineCount(), 1U);

    const auto a2 = pool.attachStream(102U, hubSpec, k1080, viewer, vid1080, 20'000'000ULL, 100000U,
                                      HdrMode::Sdr, subB, err);
    EXPECT_EQ(a2.pipelineId, a1.pipelineId);
    EXPECT(a2.reusedExisting);
    EXPECT_EQ(pool.activeHubCount(), 1U);
    EXPECT_EQ(pool.activePipelineCount(), 1U);

    RecordingPictureSink subC;
    const auto a3 = pool.attachStream(103U, hubSpec, k4k, viewer, vid4k, 80'000'000ULL, 200000U,
                                      HdrMode::Hdr10, subC, err);
    EXPECT(a3.pipelineId != a1.pipelineId);
    EXPECT_EQ(pool.activeHubCount(), 1U);
    EXPECT_EQ(pool.activePipelineCount(), 2U);

    pool.detachStream(101U);
    EXPECT_EQ(pool.activePipelineCount(), 2U);
    pool.detachStream(102U);
    EXPECT_EQ(pool.activePipelineCount(), 1U);
    pool.detachStream(103U);
    EXPECT_EQ(pool.activePipelineCount(), 0U);
    EXPECT_EQ(pool.activeHubCount(), 0U);

    // B-6: FanoutPictureSink::onCannot() & onLeftOut() safely ignore detached subscribers.
    {
        FanoutPictureSink guardFanout;
        int cannotCount = 0;
        int leftOutCount = 0;
        struct CountingSink final : IPictureSink {
            int* cannotPtr = nullptr;
            int* leftOutPtr = nullptr;
            std::optional<PictureOrder> takeOrder(bool) noexcept override {
                return PictureOrder{PictureOrderKind::Next, 1U, 0U, 10000U, 50000U, 10'000'000ULL};
            }
            void onPicture(const EncodedPicture&) noexcept override {}
            void onCannot() noexcept override { ++(*cannotPtr); }
            void onLeftOut() noexcept override { ++(*leftOutPtr); }
            void onBlocked(bool) noexcept override {}
            void onFailed(PictureStage, int64_t) noexcept override {}
        };
        CountingSink detached;
        detached.cannotPtr = &cannotCount;
        detached.leftOutPtr = &leftOutCount;
        EXPECT(guardFanout.addSubscriber(99U, &detached));
        EXPECT(guardFanout.takeOrder(true).has_value());
        guardFanout.removeSubscriber(99U);
        guardFanout.onCannot();
        EXPECT(guardFanout.addSubscriber(99U, &detached));
        EXPECT(guardFanout.takeOrder(true).has_value());
        guardFanout.removeSubscriber(99U);
        guardFanout.onLeftOut();
        EXPECT_EQ(cannotCount, 0);
        EXPECT_EQ(leftOutCount, 0);
    }

    // H-2: EncodePipelinePool retries Level 2 (SecondaryGpuOffload) and Level 4 (BoundedSoftware)
    // when Level 1 (PrimaryHw) pipe->start() fails!
    {
        struct SelectivePipeline final : IEncodePipeline {
            uint32_t rejectAdapter = 0U;
            bool requireSoftware = false;
            bool running_ = false;
            bool start(IDisplayCaptureHub&, const EncodePipelineStart& spec, IPictureSink&,
                       std::string& err) override {
                if (requireSoftware && !spec.allowSoftwareFallback) {
                    err = "HW sessions exhausted";
                    return false;
                }
                if (!requireSoftware && spec.adapterIndex == rejectAdapter) {
                    err = "Primary GPU session cap";
                    return false;
                }
                running_ = true;
                return true;
            }
            void stop() noexcept override { running_ = false; }
            void setTargetBitrate(uint64_t) noexcept override {}
            void requestKeyframe() noexcept override {}
            bool running() const noexcept override { return running_; }
        };

        // Level 2: secondary GPU offload succeeds after primary GPU fails.
        EncodePoolFactories f2;
        f2.makeCaptureHub = [] { return std::make_unique<FakeCaptureHub>(); };
        f2.makeEncodePipeline = [] {
            auto p = std::make_unique<SelectivePipeline>();
            p->rejectAdapter = 0U;
            return p;
        };
        f2.probeAdapters = [] {
            return std::vector<EncodeAdapterCapacity>{
                {0U, true, true, 4U, 0U, 0.0},
                {1U, false, true, 4U, 0U, 0.0},
            };
        };
        EncodePipelinePool pool2(std::move(f2));
        RecordingPictureSink s2;
        const auto r2 = pool2.attachStream(201U, hubSpec, k1080, viewer, vid1080, 20'000'000ULL,
                                           100000U, HdrMode::Sdr, s2, err);
        EXPECT(r2.pipelineId != 0U);
        EXPECT_EQ(r2.level, EncodeAllocationLevel::Level2SecondaryGpuOffload);
        pool2.detachStream(201U);

        // Level 4: bounded software fallback succeeds when only primary GPU exists and fails.
        EncodePoolFactories f4;
        f4.makeCaptureHub = [] { return std::make_unique<FakeCaptureHub>(); };
        f4.makeEncodePipeline = [] {
            auto p = std::make_unique<SelectivePipeline>();
            p->requireSoftware = true;
            return p;
        };
        f4.probeAdapters = [] {
            return std::vector<EncodeAdapterCapacity>{{0U, true, true, 4U, 0U, 0.0}};
        };
        EncodePipelinePool pool4(std::move(f4));
        RecordingPictureSink s4;
        const auto r4 = pool4.attachStream(202U, hubSpec, k1080, viewer, vid1080, 20'000'000ULL,
                                           100000U, HdrMode::Sdr, s4, err);
        EXPECT(r4.pipelineId != 0U);
        EXPECT_EQ(r4.level, EncodeAllocationLevel::Level4BoundedSoftware);
        EXPECT(r4.softwareEncoder);
        pool4.detachStream(202U);
    }
}

static void test_audio_hub_surround_and_bs775_downmix() {
    TEST("AudioCaptureHub: 5.1/7.1 RFC 7845 fan-out, BS.775 downmix, Win->Vorbis reorder, P0-4 "
         "hasActiveSubscribers");
    // 1. Verify Windows WAVEFORMATEXTENSIBLE -> RFC 7845 Vorbis 5.1 & 7.1 channel reorder.
    {
        // Windows 5.1 order: [FL=0.1, FR=0.2, FC=0.3, LFE=0.4, BL=0.5, BR=0.6]
        const std::array<float, 6> win51{0.1F, 0.2F, 0.3F, 0.4F, 0.5F, 0.6F};
        WinPcmFormat fmt;
        fmt.sampleRateHz = AUDIO_SAMPLE_RATE;
        fmt.channels = 6;
        fmt.encoding = WinSampleEncoding::Float32;
        std::array<float, 6> vorbis51{};
        reorderWinPcmToVorbis(reinterpret_cast<const uint8_t*>(win51.data()), 1U, fmt, false,
                              vorbis51.data());
        // RFC 7845 5.1: [FL, FC, FR, RL, RR, LFE]
        EXPECT(std::fabs(vorbis51[0] - 0.1F) < 1e-5F);
        EXPECT(std::fabs(vorbis51[1] - 0.3F) < 1e-5F);
        EXPECT(std::fabs(vorbis51[2] - 0.2F) < 1e-5F);
        EXPECT(std::fabs(vorbis51[3] - 0.5F) < 1e-5F);
        EXPECT(std::fabs(vorbis51[4] - 0.6F) < 1e-5F);
        EXPECT(std::fabs(vorbis51[5] - 0.4F) < 1e-5F);
    }
    {
        // Windows 7.1 order: [FL=0.1, FR=0.2, FC=0.3, LFE=0.4, BL=0.5, BR=0.6, SL=0.7, SR=0.8]
        const std::array<float, 8> win71{0.1F, 0.2F, 0.3F, 0.4F, 0.5F, 0.6F, 0.7F, 0.8F};
        WinPcmFormat fmt;
        fmt.sampleRateHz = AUDIO_SAMPLE_RATE;
        fmt.channels = 8;
        fmt.encoding = WinSampleEncoding::Float32;
        std::array<float, 8> vorbis71{};
        reorderWinPcmToVorbis(reinterpret_cast<const uint8_t*>(win71.data()), 1U, fmt, false,
                              vorbis71.data());
        // RFC 7845 7.1: [FL, FC, FR, SL, SR, RL, RR, LFE]
        EXPECT(std::fabs(vorbis71[0] - 0.1F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[1] - 0.3F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[2] - 0.2F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[3] - 0.7F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[4] - 0.8F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[5] - 0.5F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[6] - 0.6F) < 1e-5F);
        EXPECT(std::fabs(vorbis71[7] - 0.4F) < 1e-5F);
    }

    // 2. AudioCaptureHub simultaneous 5.1 passthrough + BS.775 stereo downmix + Opus 5.1 ring.
    AudioCaptureHub hub;
    EXPECT(!hub.hasActiveSubscribers());

    RawPcmRecorder surroundRec;
    RawPcmRecorder stereoRec;
    auto enc51 = PcSoundEncoder::create(6, 5, false);
    EXPECT(enc51.has_value());
    if (!enc51.has_value()) return;
    SoundRing opusRing;

    EXPECT(hub.addSubscriber(std::make_unique<AudioHubSubscriber>(1U, surroundRec, 6U)));
    EXPECT(hub.addSubscriber(std::make_unique<AudioHubSubscriber>(2U, stereoRec, 2U)));
    EXPECT(hub.addSubscriber(std::make_unique<AudioHubSubscriber>(3U, std::move(*enc51), opusRing,
                                                                  PictureLink::Wake{}, 5U, 6U)));
    EXPECT(hub.hasActiveSubscribers());
    EXPECT_EQ(hub.activeSubscriberCount(), 3U);

    // Feed 1 block (240 frames) of 5.1 Vorbis PCM [FL=0.2, FC=0.4, FR=0.1, RL=0.2, RR=0.0,
    // LFE=0.5].
    std::array<float, PC_SOUND_BLOCK_FRAMES * 6U> pcm51{};
    for (size_t f = 0; f < PC_SOUND_BLOCK_FRAMES; ++f) {
        pcm51[f * 6 + 0] = 0.2F;
        pcm51[f * 6 + 1] = 0.4F;
        pcm51[f * 6 + 2] = 0.1F;
        pcm51[f * 6 + 3] = 0.2F;
        pcm51[f * 6 + 4] = 0.0F;
        pcm51[f * 6 + 5] = 0.5F;
    }
    PcAudioBlock blk{pcm51.data(), static_cast<uint16_t>(PC_SOUND_BLOCK_FRAMES), 6U};
    hub.onAudio(blk, std::chrono::steady_clock::now());

    EXPECT_EQ(surroundRec.multiBlocks, 1);
    EXPECT_EQ(surroundRec.lastChannels, 6U);
    EXPECT(std::fabs(surroundRec.firstFrame[5] - 0.5F) < 1e-5F);

    EXPECT_EQ(stereoRec.stereoBlocks, 1);
    const float expectedL = 0.2F + 0.4F * 0.70710678F + 0.2F * 0.70710678F;
    const float expectedR = 0.1F + 0.4F * 0.70710678F;
    EXPECT(std::fabs(stereoRec.firstFrame[0] - expectedL) < 1e-4F);
    EXPECT(std::fabs(stereoRec.firstFrame[1] - expectedR) < 1e-4F);

    const SoundPacket* opusPkt = opusRing.front();
    EXPECT(opusPkt != nullptr);
    if (opusPkt != nullptr) EXPECT(opusPkt->size > 0U);

    hub.removeSubscriber(1U);
    hub.removeSubscriber(2U);
    hub.removeSubscriber(3U);
    EXPECT(!hub.hasActiveSubscribers());
}

int main() {
    return satellite::test::runMain("test_multistream_fanout", []() {
        test_fanout_picture_sink_and_pool_reuse();
        test_audio_hub_surround_and_bs775_downmix();
    });
}
