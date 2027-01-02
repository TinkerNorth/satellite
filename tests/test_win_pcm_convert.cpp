// SPDX-License-Identifier: LGPL-3.0-or-later

#include "platform/windows/screen/win_pcm_convert.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

using Clock = std::chrono::steady_clock;

class RecordingSink final : public ISoundSink {
  public:
    struct Block {
        std::array<float, PC_SOUND_BLOCK_SAMPLES> samples{};
        Clock::time_point capturedAt{};
    };

    void onSound(PcSoundBlock block, Clock::time_point capturedAt) noexcept override {
        try {
            Block copy;
            std::copy(block.begin(), block.end(), copy.samples.begin());
            copy.capturedAt = capturedAt;
            blocks_.push_back(copy);
        } catch (...) { overflow_ = true; }
    }

    void onSoundFailed(int64_t code) noexcept override { failedCode_ = code; }

    void onAudio(const PcAudioBlock& block, Clock::time_point capturedAt) noexcept override {
        try {
            MultiBlock copy;
            copy.channels = block.channels;
            copy.capturedAt = capturedAt;
            copy.samples.assign(block.interleaved,
                                block.interleaved + size_t{block.frames} * block.channels);
            multiBlocks_.push_back(std::move(copy));
        } catch (...) { overflow_ = true; }
    }

    struct MultiBlock {
        uint8_t channels = 0;
        std::vector<float> samples;
        Clock::time_point capturedAt{};
    };

    const std::vector<MultiBlock>& multiBlocks() const { return multiBlocks_; }

    std::vector<float> flattened() const {
        std::vector<float> out;
        out.reserve(blocks_.size() * PC_SOUND_BLOCK_SAMPLES);
        for (const Block& b : blocks_) {
            out.insert(out.end(), b.samples.begin(), b.samples.end());
        }
        return out;
    }

    const std::vector<Block>& blocks() const { return blocks_; }
    void clear() { blocks_.clear(); }

  private:
    std::vector<Block> blocks_;
    std::vector<MultiBlock> multiBlocks_;
    int64_t failedCode_ = 0;
    bool overflow_ = false;
};

bool near(float actual, float expected, float eps = 1e-4F) {
    return std::fabs(actual - expected) <= eps;
}

std::vector<float> makeStereoTone(uint32_t rateHz, double freqHz, size_t frames, float ampL,
                                  float ampR) {
    std::vector<float> pcm(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(rateHz);
        const double s = std::sin(2.0 * std::numbers::pi * freqHz * t);
        pcm[2 * i] = static_cast<float>(s * static_cast<double>(ampL));
        pcm[2 * i + 1] = static_cast<float>(s * static_cast<double>(ampR));
    }
    return pcm;
}

double channelRms(const std::vector<float>& stereo, size_t channel, size_t skipFrames) {
    const size_t frames = stereo.size() / 2;
    if (frames <= skipFrames) return 0.0;
    double sum = 0.0;
    for (size_t f = skipFrames; f < frames; ++f) {
        const auto v = static_cast<double>(stereo[f * 2 + channel]);
        sum += v * v;
    }
    return std::sqrt(sum / static_cast<double>(frames - skipFrames));
}

double zeroCrossFreq(const std::vector<float>& stereo, size_t channel, uint32_t rateHz,
                     size_t skipFrames) {
    const size_t frames = stereo.size() / 2;
    if (frames <= skipFrames + 1) return 0.0;
    int crossings = 0;
    for (size_t f = skipFrames + 1; f < frames; ++f) {
        const float prev = stereo[(f - 1) * 2 + channel];
        const float cur = stereo[f * 2 + channel];
        if (prev < 0.0F && cur >= 0.0F) crossings++;
    }
    const double seconds = static_cast<double>(frames - skipFrames - 1) / rateHz;
    return seconds > 0.0 ? static_cast<double>(crossings) / seconds : 0.0;
}

void pushFloatStereo(WinPcmPipeline& pipeline, const std::vector<float>& stereo,
                     Clock::time_point start, ISoundSink& sink) {
    pipeline.push(reinterpret_cast<const uint8_t*>(stereo.data()), stereo.size() / 2, false, start,
                  sink);
}

void testFormatValidationAndDescription() {
    TEST("valid formats are accepted and invalid rates or channel counts are refused");
    EXPECT(isValidWinPcmFormat({48000, 2, 0, WinSampleEncoding::Float32, 32}));
    EXPECT(isValidWinPcmFormat({44100, 1, 0, WinSampleEncoding::Int16, 16}));
    EXPECT(isValidWinPcmFormat({192000, 8, 0, WinSampleEncoding::Int24In32, 24}));
    EXPECT(!isValidWinPcmFormat({0, 2, 0, WinSampleEncoding::Float32, 32}));
    EXPECT(!isValidWinPcmFormat({48000, 0, 0, WinSampleEncoding::Float32, 32}));
    EXPECT(!isValidWinPcmFormat({48000, 17, 0, WinSampleEncoding::Float32, 32}));
    EXPECT(!isValidWinPcmFormat({4000, 2, 0, WinSampleEncoding::Float32, 32}));
    EXPECT(!isValidWinPcmFormat({1000000, 2, 0, WinSampleEncoding::Float32, 32}));

    TEST("format description names rate, channel count and sample encoding");
    EXPECT_EQ(describeWinPcmFormat({48000, 2, 0, WinSampleEncoding::Float32, 32}),
              std::string("48000 Hz, 2 ch, float32"));
    EXPECT_EQ(describeWinPcmFormat({96000, 6, 0, WinSampleEncoding::Int24In32, 24}),
              std::string("96000 Hz, 6 ch, pcm24"));
    EXPECT_EQ(bytesPerSample(WinSampleEncoding::Float32), size_t{4});
    EXPECT_EQ(bytesPerSample(WinSampleEncoding::Int16), size_t{2});
    EXPECT_EQ(bytesPerSample(WinSampleEncoding::Int24Packed), size_t{3});
    EXPECT_EQ(bytesPerSample(WinSampleEncoding::Int24In32), size_t{4});
    EXPECT_EQ(bytesPerSample(WinSampleEncoding::Int32), size_t{4});
}

void testSampleEncodingsAndMonoStereo() {
    TEST("mono duplicates full-scale signal equally to left and right");
    const WinPcmFormat monoFmt{48000, 1, WIN_SPEAKER_FRONT_CENTER, WinSampleEncoding::Float32, 32};
    const WinDownmixMatrix monoMat = buildWinDownmixMatrix(monoFmt.channels, monoFmt.channelMask);
    const std::array<float, 2> monoIn{0.5F, -0.25F};
    std::array<float, 4> stereoOut{};
    downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(monoIn.data()), 2, monoFmt, monoMat,
                          false, stereoOut.data());
    EXPECT(near(stereoOut[0], 0.5F) && near(stereoOut[1], 0.5F));
    EXPECT(near(stereoOut[2], -0.25F) && near(stereoOut[3], -0.25F));

    TEST("PCM16, packed PCM24, PCM24-in-32 and PCM32 decode to normalized float32");
    const WinDownmixMatrix stMat = buildWinDownmixMatrix(2, 0);
    {
        const WinPcmFormat fmt{48000, 2, 0, WinSampleEncoding::Int16, 16};
        const std::array<int16_t, 2> in{16384, -32768};
        std::array<float, 2> out{};
        downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(in.data()), 1, fmt, stMat, false,
                              out.data());
        EXPECT(near(out[0], 0.5F, 1e-4F));
        EXPECT(near(out[1], -1.0F, 1e-4F));
    }
    {
        // Little-endian signed 24-bit: +0x400000 (+0.5), -0x800000 (-1.0)
        const WinPcmFormat fmt{48000, 2, 0, WinSampleEncoding::Int24Packed, 24};
        const std::array<uint8_t, 6> in{0x00U, 0x00U, 0x40U, 0x00U, 0x00U, 0x80U};
        std::array<float, 2> out{};
        downmixWinPcmToStereo(in.data(), 1, fmt, stMat, false, out.data());
        EXPECT(near(out[0], 0.5F, 1e-4F));
        EXPECT(near(out[1], -1.0F, 1e-4F));
    }
    {
        // WASAPI 24-in-32 stores valid 24 bits left-justified in the 32-bit container.
        const WinPcmFormat fmt{48000, 2, 0, WinSampleEncoding::Int24In32, 24};
        const std::array<int32_t, 2> in{0x40000000, static_cast<int32_t>(0x80000000U)};
        std::array<float, 2> out{};
        downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(in.data()), 1, fmt, stMat, false,
                              out.data());
        EXPECT(near(out[0], 0.5F, 1e-4F));
        EXPECT(near(out[1], -1.0F, 1e-4F));
    }
    {
        const WinPcmFormat fmt{48000, 2, 0, WinSampleEncoding::Int32, 32};
        const std::array<int32_t, 2> in{0x40000000, -0x40000000};
        std::array<float, 2> out{};
        downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(in.data()), 1, fmt, stMat, false,
                              out.data());
        EXPECT(near(out[0], 0.5F, 1e-4F));
        EXPECT(near(out[1], -0.5F, 1e-4F));
    }
}

void testItuSurroundDownmix() {
    TEST("5.1 surround follows ITU-R BS.775 weights: FL/FR 1.0, FC/BL/BR 1/sqrt(2), LFE omitted");
    const uint32_t mask51Back = WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT |
                                WIN_SPEAKER_FRONT_CENTER | WIN_SPEAKER_LOW_FREQUENCY |
                                WIN_SPEAKER_BACK_LEFT | WIN_SPEAKER_BACK_RIGHT;
    const WinPcmFormat fmt51{48000, 6, mask51Back, WinSampleEncoding::Float32, 32};
    const WinDownmixMatrix mat51 = buildWinDownmixMatrix(6, mask51Back);

    const auto probe = [&](const std::array<float, 6>& in, float expectL, float expectR) {
        std::array<float, 2> out{};
        downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(in.data()), 1, fmt51, mat51, false,
                              out.data());
        EXPECT_TELLING(near(out[0], expectL) && near(out[1], expectR),
                       "got (" << out[0] << ", " << out[1] << "), expected (" << expectL << ", "
                               << expectR << ")");
    };
    probe({0.8F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F}, 0.8F, 0.0F);
    probe({0.0F, 0.8F, 0.0F, 0.0F, 0.0F, 0.0F}, 0.0F, 0.8F);
    probe({0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F}, ITU_BS775_CENTER_GAIN, ITU_BS775_CENTER_GAIN);
    probe({0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F}, 0.0F, 0.0F); // LFE omitted
    probe({0.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F}, ITU_BS775_SURROUND_GAIN, 0.0F);
    probe({0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 1.0F}, 0.0F, ITU_BS775_SURROUND_GAIN);

    TEST("5.1 with side surrounds and unspecified mask 0 both downmix identically");
    const uint32_t mask51Side = WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT |
                                WIN_SPEAKER_FRONT_CENTER | WIN_SPEAKER_LOW_FREQUENCY |
                                WIN_SPEAKER_SIDE_LEFT | WIN_SPEAKER_SIDE_RIGHT;
    const WinDownmixMatrix matSide = buildWinDownmixMatrix(6, mask51Side);
    const WinDownmixMatrix matZero = buildWinDownmixMatrix(6, 0);
    for (size_t c = 0; c < 6; ++c) {
        EXPECT(near(matSide.left[c], mat51.left[c]) && near(matSide.right[c], mat51.right[c]));
        EXPECT(near(matZero.left[c], mat51.left[c]) && near(matZero.right[c], mat51.right[c]));
    }

    TEST("7.1 surround mixes both back and side surrounds and clamps combined peaks to [-1, 1]");
    const uint32_t mask71 = WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT |
                            WIN_SPEAKER_FRONT_CENTER | WIN_SPEAKER_LOW_FREQUENCY |
                            WIN_SPEAKER_BACK_LEFT | WIN_SPEAKER_BACK_RIGHT | WIN_SPEAKER_SIDE_LEFT |
                            WIN_SPEAKER_SIDE_RIGHT;
    const WinPcmFormat fmt71{48000, 8, mask71, WinSampleEncoding::Float32, 32};
    const WinDownmixMatrix mat71 = buildWinDownmixMatrix(8, mask71);
    const std::array<float, 8> sideOnly{0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 1.0F, -1.0F};
    std::array<float, 2> out{};
    downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(sideOnly.data()), 1, fmt71, mat71, false,
                          out.data());
    EXPECT(near(out[0], ITU_BS775_SURROUND_GAIN) && near(out[1], -ITU_BS775_SURROUND_GAIN));

    const std::array<float, 8> overload{1.0F, -1.0F, 1.0F, 1.0F, 1.0F, -1.0F, 1.0F, -1.0F};
    downmixWinPcmToStereo(reinterpret_cast<const uint8_t*>(overload.data()), 1, fmt71, mat71, false,
                          out.data());
    EXPECT_EQ(out[0], 1.0F);
    EXPECT_EQ(out[1], -1.0F);
}

void testIdentity48kChunkingAndTimestamps() {
    TEST("48 kHz stereo passes through bit-identically in 240-frame blocks with monotonic times");
    WinPcmPipeline pipeline;
    EXPECT(pipeline.configure({48000, 2, 0, WinSampleEncoding::Float32, 32}));
    EXPECT(pipeline.isIdentityRate());

    const std::vector<float> pcm = makeStereoTone(48000, 1000.0, 600, 0.6F, -0.4F);
    RecordingSink sink;
    const Clock::time_point t0 = Clock::now();
    // Feed in uneven chunks: 100 + 200 + 300 = 600 frames -> 2 full 240-frame blocks, 120 left.
    pipeline.push(reinterpret_cast<const uint8_t*>(pcm.data()), 100, false, t0, sink);
    EXPECT_EQ(sink.blocks().size(), size_t{0});

    const auto t1 = t0 + std::chrono::microseconds(100 * 1'000'000 / 48000);
    pipeline.push(reinterpret_cast<const uint8_t*>(pcm.data() + ptrdiff_t{100} * 2), 200, false, t1,
                  sink);
    EXPECT_EQ(sink.blocks().size(), size_t{1});

    const auto t2 = t0 + std::chrono::microseconds(300 * 1'000'000 / 48000);
    pipeline.push(reinterpret_cast<const uint8_t*>(pcm.data() + ptrdiff_t{300} * 2), 300, false, t2,
                  sink);
    EXPECT_EQ(sink.blocks().size(), size_t{2});

    const std::vector<float> flat = sink.flattened();
    EXPECT_EQ(flat.size(), size_t{480} * 2);
    for (size_t i = 0; i < flat.size(); ++i) EXPECT_EQ(flat[i], pcm[i]);

    const auto dtUs = std::chrono::duration_cast<std::chrono::microseconds>(
                          sink.blocks()[1].capturedAt - sink.blocks()[0].capturedAt)
                          .count();
    EXPECT_TELLING(dtUs >= 4990 && dtUs <= 5010, "dtUs=" << dtUs);
}

void testResamplingRatesTo48k() {
    const std::array<uint32_t, 4> rates{44100, 88200, 96000, 192000};
    for (const uint32_t rate : rates) {
        TEST("resampling " + std::to_string(rate) +
             " Hz -> 48 kHz preserves 1 kHz pitch, level and stereo separation");
        WinPcmPipeline pipeline;
        EXPECT(pipeline.configure({rate, 2, 0, WinSampleEncoding::Float32, 32}));
        EXPECT(!pipeline.isIdentityRate());

        // 150 ms of input: long enough for filter settle and accurate zero-crossing count.
        const size_t inFrames = static_cast<size_t>(rate) * 150 / 1000;
        const std::vector<float> in = makeStereoTone(rate, 1000.0, inFrames, 0.7F, 0.0F);
        RecordingSink sink;
        pushFloatStereo(pipeline, in, Clock::now(), sink);

        const std::vector<float> out = sink.flattened();
        const size_t outFrames = out.size() / 2;
        const size_t expectedFrames = 48000 * 150 / 1000; // 7200 frames -> 29..30 blocks
        EXPECT_TELLING(outFrames >= expectedFrames - 480 && outFrames <= expectedFrames + 240,
                       "rate=" << rate << " outFrames=" << outFrames);

        const double freq = zeroCrossFreq(out, 0, 48000, 240);
        EXPECT_TELLING(std::fabs(freq - 1000.0) < 25.0, "rate=" << rate << " freq=" << freq);

        const double inRms = channelRms(in, 0, 200);
        const double outRmsL = channelRms(out, 0, 240);
        const double outRmsR = channelRms(out, 1, 240);
        EXPECT_TELLING(outRmsL > inRms * 0.90 && outRmsL < inRms * 1.10,
                       "rate=" << rate << " inRms=" << inRms << " outRmsL=" << outRmsL);
        EXPECT_TELLING(outRmsR < 1e-6, "rate=" << rate << " bleed outRmsR=" << outRmsR);
    }

    TEST("44.1 kHz -> 48 kHz holds unity DC gain across all polyphase branches");
    WinPcmPipeline dcPipe;
    EXPECT(dcPipe.configure({44100, 2, 0, WinSampleEncoding::Float32, 32}));
    const std::vector<float> dcIn(size_t{4410} * 2, 0.5F);
    RecordingSink dcSink;
    pushFloatStereo(dcPipe, dcIn, Clock::now(), dcSink);
    const std::vector<float> dcOut = dcSink.flattened();
    EXPECT(dcOut.size() >= size_t{4000} * 2);
    float maxErr = 0.0F;
    for (size_t i = size_t{480} * 2; i < dcOut.size(); ++i) {
        maxErr = std::max(maxErr, std::fabs(dcOut[i] - 0.5F));
    }
    EXPECT_TELLING(maxErr < 0.002F, "DC ripple maxErr=" << maxErr);
}

void testAntiAliasingDecimation() {
    struct Case {
        uint32_t rateHz;
        double aliasToneHz;
    };
    const std::array<Case, 3> cases{{{88200, 38000.0}, {96000, 40000.0}, {192000, 80000.0}}};
    for (const Case& c : cases) {
        TEST("decimating " + std::to_string(c.rateHz) + " Hz -> 48 kHz rejects " +
             std::to_string(static_cast<int>(c.aliasToneHz)) + " Hz instead of folding it in");
        WinPcmPipeline pipeline;
        EXPECT(pipeline.configure({c.rateHz, 2, 0, WinSampleEncoding::Float32, 32}));
        const size_t inFrames = static_cast<size_t>(c.rateHz) * 100 / 1000;
        const std::vector<float> in = makeStereoTone(c.rateHz, c.aliasToneHz, inFrames, 0.8F, 0.8F);
        RecordingSink sink;
        pushFloatStereo(pipeline, in, Clock::now(), sink);
        const std::vector<float> out = sink.flattened();
        const double inRms = channelRms(in, 0, 200);
        const double outRms = channelRms(out, 0, 480);
        EXPECT_TELLING(outRms < inRms * 0.02,
                       "rate=" << c.rateHz << " outRms=" << outRms << " inRms=" << inRms);
    }
}

void testStreamingChunkInvariance() {
    TEST("chunking 44.1 kHz input at odd boundaries matches one-shot output sample-for-sample");
    const std::vector<float> in = makeStereoTone(44100, 750.0, 4410, 0.6F, 0.3F);

    WinPcmPipeline oneShot;
    EXPECT(oneShot.configure({44100, 2, 0, WinSampleEncoding::Float32, 32}));
    RecordingSink wholeSink;
    pushFloatStereo(oneShot, in, Clock::now(), wholeSink);

    WinPcmPipeline chunked;
    EXPECT(chunked.configure({44100, 2, 0, WinSampleEncoding::Float32, 32}));
    RecordingSink pieceSink;
    const Clock::time_point base = Clock::now();
    constexpr size_t CHUNK_FRAMES = 73;
    for (size_t offset = 0; offset < 4410; offset += CHUNK_FRAMES) {
        const size_t count = std::min(CHUNK_FRAMES, size_t{4410} - offset);
        const auto ts = base + std::chrono::microseconds(offset * 1'000'000 / 44100);
        chunked.push(reinterpret_cast<const uint8_t*>(in.data() + offset * 2), count, false, ts,
                     pieceSink);
    }

    const std::vector<float> whole = wholeSink.flattened();
    const std::vector<float> pieces = pieceSink.flattened();
    EXPECT_EQ(pieces.size(), whole.size());
    EXPECT(pieces == whole);
}

void testSilenceAndTailFlush() {
    TEST("silent flag ignores input pointer and produces exact 0.0F blocks");
    WinPcmPipeline pipeline;
    EXPECT(pipeline.configure({44100, 2, 0, WinSampleEncoding::Float32, 32}));
    RecordingSink sink;
    // Pass nullptr with silent=true: must never dereference data.
    pipeline.push(nullptr, 2000, true, Clock::now(), sink);
    EXPECT(!sink.blocks().empty());
    for (const float sample : sink.flattened()) EXPECT_EQ(sample, 0.0F);
    EXPECT(!pipeline.hasPendingAudio());

    TEST("flushSilenceTail drains partial non-silent block and emits zero tail cleanly");
    WinPcmPipeline tailPipe;
    EXPECT(tailPipe.configure({48000, 2, 0, WinSampleEncoding::Float32, 32}));
    const std::vector<float> partial(size_t{100} * 2, 0.5F);
    RecordingSink tailSink;
    pushFloatStereo(tailPipe, partial, Clock::now(), tailSink);
    EXPECT_EQ(tailSink.blocks().size(), size_t{0});
    EXPECT(tailPipe.hasPendingAudio());

    tailPipe.flushSilenceTail(4, Clock::now(), tailSink);
    EXPECT(!tailPipe.hasPendingAudio());
    EXPECT_EQ(tailSink.blocks().size(), size_t{5}); // 1 partial-padded + 4 pure-zero tail
    EXPECT(near(tailSink.blocks()[0].samples[0], 0.5F));
    EXPECT_EQ(tailSink.blocks()[0].samples[size_t{100} * 2], 0.0F);
    for (size_t b = 1; b < tailSink.blocks().size(); ++b) {
        for (const float s : tailSink.blocks()[b].samples) EXPECT_EQ(s, 0.0F);
    }
}

void testMultichannelResamplingAndGroupDelayTimestamp() {
    TEST("5.1/7.1 multichannel resampling preserves discrete LFE while stereo downmix omits LFE "
         "and timestamps compensate for groupDelayUs()");
    for (const uint16_t ch : {uint16_t{6}, uint16_t{8}}) {
        WinPcmPipeline multi;
        const WinPcmFormat fmt{96000, ch, 0, WinSampleEncoding::Float32, 32};
        EXPECT(multi.configure(fmt, /*preserveMultichannel=*/true));
        EXPECT_EQ(multi.outputChannels(), static_cast<uint8_t>(ch));
        EXPECT(multi.groupDelayUs() > 100.0);

        const size_t inFrames = 9600U; // 100 ms at 96 kHz
        std::vector<float> in(inFrames * ch, 0.0F);
        for (size_t f = 0U; f < inFrames; ++f) {
            const double t = static_cast<double>(f) / 96000.0;
            // Put 1 kHz on FL (Windows idx 0) and 80 Hz on LFE (Windows idx 3).
            in[f * ch + 0U] =
                0.6F * static_cast<float>(std::sin(2.0 * std::numbers::pi * 1000.0 * t));
            in[f * ch + 3U] =
                0.5F * static_cast<float>(std::sin(2.0 * std::numbers::pi * 80.0 * t));
        }

        RecordingSink sink;
        const Clock::time_point t0 = Clock::now();
        multi.push(reinterpret_cast<const uint8_t*>(in.data()), inFrames, false, t0, sink);
        EXPECT(sink.blocks().empty());
        EXPECT(sink.multiBlocks().size() >= 19U);
        EXPECT_EQ(sink.multiBlocks()[0].channels, static_cast<uint8_t>(ch));

        // First block timestamp must be shifted earlier by groupDelayUs().
        const auto shiftUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                 t0 - sink.multiBlocks()[0].capturedAt)
                                 .count();
        EXPECT_TELLING(
            std::abs(shiftUs - static_cast<int64_t>(std::llround(multi.groupDelayUs()))) <= 2,
            "shiftUs=" << shiftUs << " groupDelayUs=" << multi.groupDelayUs());

        // In RFC 7845 Vorbis order, FL is index 0 and LFE is the last channel (5 or 7).
        double flSq = 0.0;
        double lfeSq = 0.0;
        size_t count = 0U;
        for (size_t b = 2U; b < sink.multiBlocks().size(); ++b) {
            const auto& samples = sink.multiBlocks()[b].samples;
            for (size_t f = 0U; f < PC_SOUND_BLOCK_FRAMES; ++f) {
                const double fl = samples[f * ch + 0U];
                const double lfe = samples[f * ch + (ch - 1U)];
                flSq += fl * fl;
                lfeSq += lfe * lfe;
                ++count;
            }
        }
        const double flRms = std::sqrt(flSq / static_cast<double>(count));
        const double lfeRms = std::sqrt(lfeSq / static_cast<double>(count));
        EXPECT_TELLING(flRms > 0.35 && flRms < 0.50, "ch=" << ch << " flRms=" << flRms);
        EXPECT_TELLING(lfeRms > 0.30 && lfeRms < 0.42, "ch=" << ch << " lfeRms=" << lfeRms);
    }
}

} // namespace

int main() {
    return satellite::test::runMain("win_pcm_convert", [] {
        testFormatValidationAndDescription();
        testSampleEncodingsAndMonoStereo();
        testItuSurroundDownmix();
        testIdentity48kChunkingAndTimestamps();
        testResamplingRatesTo48k();
        testAntiAliasingDecimation();
        testStreamingChunkInvariance();
        testSilenceAndTailFlush();
        testMultichannelResamplingAndGroupDelayTimestamp();
    });
}
