// SPDX-License-Identifier: LGPL-3.0-or-later
// Float32 downmix, rational resampling (44.1 / 48 / 96 kHz -> 48 kHz), and
// 5 ms (240-frame) stereo block emission for macOS PC sound capture.
#include "adapters/screen/mac_sound_resampler.h"
#include "test_util.h"

#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

using namespace satellite::screen;

namespace {

double dftMagnitudeAt(const std::vector<float>& mono, double sampleRate, double freqHz) {
    double re = 0.0;
    double im = 0.0;
    const double step = 2.0 * std::numbers::pi * freqHz / sampleRate;
    for (size_t i = 0U; i < mono.size(); ++i) {
        const double angle = step * static_cast<double>(i);
        re += static_cast<double>(mono[i]) * std::cos(angle);
        im -= static_cast<double>(mono[i]) * std::sin(angle);
    }
    return 2.0 * std::hypot(re, im) / static_cast<double>(mono.size());
}

void testPassthrough48kReblocking() {
    TEST("48 kHz stereo re-blocks arbitrary input chunks into exact 240-frame PcSoundBlocks");
    MacSoundResampler resampler;
    EXPECT(resampler.configure(48'000U, 2U));
    EXPECT(resampler.identityRate());

    std::vector<float> emittedLeft;
    std::vector<float> emittedRight;
    size_t blocks = 0U;
    const auto t0 = MacSoundResampler::Clock::now();

    std::vector<float> input(size_t{1000} * 2U, 0.0F);
    for (size_t i = 0U; i < 1000U; ++i) {
        input[2U * i] = static_cast<float>(i) / 1000.0F;
        input[2U * i + 1U] = -static_cast<float>(i) / 1000.0F;
    }

    // Feed in uneven chunks (137, 200, 663) totaling 1000 frames -> 4 full 240-frame blocks (960).
    for (const std::pair<size_t, size_t>& span :
         {std::pair<size_t, size_t>{0U, 137U}, {137U, 200U}, {337U, 663U}}) {
        resampler.pushInterleaved(
            input.data() + span.first * 2U, span.second,
            t0 + std::chrono::microseconds((span.first * 1'000'000ULL) / 48'000U),
            [&](PcSoundBlock block, MacSoundResampler::Clock::time_point) {
                ++blocks;
                for (size_t f = 0U; f < PC_SOUND_BLOCK_FRAMES; ++f) {
                    emittedLeft.push_back(block[2U * f]);
                    emittedRight.push_back(block[2U * f + 1U]);
                }
            });
    }
    EXPECT_EQ(blocks, size_t{4});
    EXPECT_EQ(emittedLeft.size(), size_t{960});
    for (size_t i = 0U; i < emittedLeft.size(); ++i) {
        EXPECT(std::fabs(emittedLeft[i] - static_cast<float>(i) / 1000.0F) < 1e-6F);
        EXPECT(std::fabs(emittedRight[i] + static_cast<float>(i) / 1000.0F) < 1e-6F);
    }
}

void testResample96kAnd44100To48k() {
    for (const uint32_t rate : {96'000U, 44'100U}) {
        TEST(rate == 96'000U ? "96 kHz stereo sine resamples cleanly to 48 kHz"
                             : "44.1 kHz stereo sine resamples cleanly to 48 kHz");
        MacSoundResampler resampler;
        EXPECT(resampler.configure(rate, 2U));
        EXPECT(!resampler.identityRate());

        constexpr double TONE_HZ = 1000.0;
        const size_t totalIn = rate / 2U; // 0.5 s
        std::vector<float> in(totalIn * 2U, 0.0F);
        for (size_t i = 0U; i < totalIn; ++i) {
            const auto s = static_cast<float>(
                0.5 * std::sin(2.0 * std::numbers::pi * TONE_HZ * static_cast<double>(i) /
                               static_cast<double>(rate)));
            in[2U * i] = s;
            in[2U * i + 1U] = s;
        }

        std::vector<float> left;
        const auto t0 = MacSoundResampler::Clock::now();
        for (size_t off = 0U; off < totalIn; off += 512U) {
            const size_t n = std::min(size_t{512}, totalIn - off);
            resampler.pushInterleaved(
                in.data() + off * 2U, n, t0,
                [&](PcSoundBlock block, MacSoundResampler::Clock::time_point) {
                    for (size_t f = 0U; f < PC_SOUND_BLOCK_FRAMES; ++f) {
                        left.push_back(block[2U * f]);
                    }
                });
        }

        // Expect ~24000 output frames (within 1 block of 0.5 s at 48 kHz).
        EXPECT(left.size() >= 23'520U && left.size() <= 24'240U);
        // Trim initial FIR settling transient (first 240 frames) before DFT check.
        const std::vector<float> steady(left.begin() + 240, left.end());
        const double atTone = dftMagnitudeAt(steady, 48'000.0, TONE_HZ);
        const double atWrong = dftMagnitudeAt(steady, 48'000.0, 2000.0);
        EXPECT_TELLING(atTone > 0.45 && atTone < 0.55, "mag@1kHz=" << atTone);
        EXPECT_TELLING(atWrong < 0.02, "mag@2kHz=" << atWrong);
    }
}

void testMonoAndPlanarDownmix() {
    TEST("mono input duplicates to stereo and planar 5.1 downmixes center into both channels");
    MacSoundResampler mono;
    EXPECT(mono.configure(48'000U, 1U));
    std::vector<float> monoIn(PC_SOUND_BLOCK_FRAMES, 0.25F);
    size_t monoBlocks = 0U;
    mono.pushInterleaved(monoIn.data(), monoIn.size(), MacSoundResampler::Clock::now(),
                         [&](PcSoundBlock block, MacSoundResampler::Clock::time_point) {
                             ++monoBlocks;
                             for (size_t f = 0U; f < PC_SOUND_BLOCK_FRAMES; ++f) {
                                 EXPECT(std::fabs(block[2U * f] - 0.25F) < 1e-6F);
                                 EXPECT(std::fabs(block[2U * f + 1U] - 0.25F) < 1e-6F);
                             }
                         });
    EXPECT_EQ(monoBlocks, size_t{1});

    MacSoundResampler surround;
    EXPECT(surround.configure(48'000U, 6U));
    std::vector<float> chL(PC_SOUND_BLOCK_FRAMES, 0.2F);
    std::vector<float> chR(PC_SOUND_BLOCK_FRAMES, 0.4F);
    std::vector<float> chC(PC_SOUND_BLOCK_FRAMES, 0.5F);
    std::vector<float> chZero(PC_SOUND_BLOCK_FRAMES, 0.0F);
    const std::array<const float*, 6> planes = {chL.data(),    chR.data(),    chC.data(),
                                                chZero.data(), chZero.data(), chZero.data()};
    size_t surrBlocks = 0U;
    surround.pushPlanar(planes.data(), 6U, PC_SOUND_BLOCK_FRAMES, MacSoundResampler::Clock::now(),
                        [&](PcSoundBlock block, MacSoundResampler::Clock::time_point) {
                            ++surrBlocks;
                            EXPECT(block[0] > 0.5F && block[0] < 0.6F);
                            EXPECT(block[1] > 0.7F && block[1] < 0.8F);
                        });
    EXPECT_EQ(surrBlocks, size_t{1});
}

void testPhaseNormalizationAndHighRateDownsampling() {
    TEST("polyphase branches have unit DC gain and scale taps for 192 kHz downsampling");
    for (const uint32_t rate : {44'100U, 96'000U, 192'000U}) {
        MacSoundResampler resampler;
        EXPECT(resampler.configure(rate, 2U, 1024U));
        EXPECT(!resampler.usingInterpolatedPolyphase());
        if (rate == 192'000U) { EXPECT(resampler.tapsPerPhase() >= 64U); }

        std::vector<float> dc(size_t{4096} * 2U, 0.5F);
        std::vector<float> outL;
        resampler.pushInterleaved(dc.data(), 4096U, MacSoundResampler::Clock::now(),
                                  [&](PcSoundBlock block, MacSoundResampler::Clock::time_point) {
                                      for (size_t f = 0U; f < PC_SOUND_BLOCK_FRAMES; ++f) {
                                          outL.push_back(block[2U * f]);
                                      }
                                  });
        EXPECT(outL.size() >= 480U);
        // After FIR settling, DC output stays rock-steady with zero phase gain ripple.
        for (size_t i = 240U; i < outL.size(); ++i) {
            EXPECT_TELLING(std::fabs(outL[i] - 0.5F) < 1e-4F,
                           "rate=" << rate << " i=" << i << " val=" << outL[i]);
        }
    }
}

void testExoticRateInterpolatedPolyphaseAndTimestampAdvance() {
    TEST("exotic rate 44101 Hz uses interpolated polyphase and advances timestamps across flushes");
    MacSoundResampler resampler;
    EXPECT(resampler.configure(44'101U, 2U, 256U));
    EXPECT(resampler.usingInterpolatedPolyphase());

    constexpr double TONE_HZ = 1000.0;
    const size_t totalIn = 22'050U;
    std::vector<float> in(totalIn * 2U, 0.0F);
    for (size_t i = 0U; i < totalIn; ++i) {
        const auto s = static_cast<float>(
            0.5 * std::sin(2.0 * std::numbers::pi * TONE_HZ * static_cast<double>(i) / 44'101.0));
        in[2U * i] = s;
        in[2U * i + 1U] = s;
    }

    std::vector<float> outL;
    std::vector<MacSoundResampler::Clock::time_point> stamps;
    const auto t0 = MacSoundResampler::Clock::now();
    // Push larger than maxInputFrames in one call to exercise chunked flushing.
    resampler.pushInterleaved(
        in.data(), totalIn, t0,
        [&](PcSoundBlock block, MacSoundResampler::Clock::time_point capturedAt) {
            stamps.push_back(capturedAt);
            for (size_t f = 0U; f < PC_SOUND_BLOCK_FRAMES; ++f) outL.push_back(block[2U * f]);
        });
    EXPECT(stamps.size() >= 90U);
    for (size_t i = 1U; i < stamps.size(); ++i) {
        const auto deltaUs =
            std::chrono::duration_cast<std::chrono::microseconds>(stamps[i] - stamps[i - 1U])
                .count();
        EXPECT_TELLING(deltaUs >= 4800 && deltaUs <= 5200, "i=" << i << " deltaUs=" << deltaUs);
    }
    const std::vector<float> steady(outL.begin() + 240, outL.end());
    const double atTone = dftMagnitudeAt(steady, 48'000.0, TONE_HZ);
    const double atHarmonic = dftMagnitudeAt(steady, 48'000.0, 2000.0);
    EXPECT_TELLING(atTone > 0.48 && atTone < 0.52, "mag@1kHz=" << atTone);
    EXPECT_TELLING(atHarmonic < 0.002, "mag@2kHz=" << atHarmonic);
}

} // namespace

int main() {
    return satellite::test::runMain("test_mac_sound_resampler", [] {
        testPassthrough48kReblocking();
        testResample96kAnd44100To48k();
        testMonoAndPlanarDownmix();
        testPhaseNormalizationAndHighRateDownsampling();
        testExoticRateInterpolatedPolyphaseAndTimestampAdvance();
    });
}
