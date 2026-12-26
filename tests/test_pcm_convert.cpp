// SPDX-License-Identifier: LGPL-3.0-or-later
// Float surround->stereo ITU-R BS.775 downmix, polyphase resampling to 48 kHz,
// 240-frame PcSoundBlock chunking, and zero hot-path allocations.
#include "core/audio/pcm_convert.h"
#include "core/screen/sound_port.h"
#include "test_util.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

static_assert(std::is_same_v<satellite::audio::StereoBlock, satellite::screen::PcSoundBlock>);

namespace {

std::atomic<bool> gCountAllocs{false};
std::atomic<uint64_t> gAllocs{0};

void* plainAlloc(size_t bytes) noexcept {
    if (gCountAllocs.load(std::memory_order_relaxed)) {
        gAllocs.fetch_add(1, std::memory_order_relaxed);
    }
    return std::malloc(bytes == 0 ? 1 : bytes);
}

void* orThrow(void* memory) {
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}

void (*volatile const giveBack)(void*) = std::free;

} // namespace

void* operator new(size_t sz) { return orThrow(plainAlloc(sz)); }
void* operator new[](size_t sz) { return orThrow(plainAlloc(sz)); }
void* operator new(size_t sz, const std::nothrow_t&) noexcept { return plainAlloc(sz); }
void* operator new[](size_t sz, const std::nothrow_t&) noexcept { return plainAlloc(sz); }
void operator delete(void* p) noexcept { giveBack(p); }
void operator delete[](void* p) noexcept { giveBack(p); }
void operator delete(void* p, size_t) noexcept { giveBack(p); }
void operator delete[](void* p, size_t) noexcept { giveBack(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { giveBack(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { giveBack(p); }

using namespace satellite::audio;

namespace {

constexpr double PI = 3.14159265358979323846;

double dftMagnitude(const std::vector<float>& channel, double freqHz, double sampleRateHz,
                    size_t skipFrames) {
    double re = 0.0;
    double im = 0.0;
    const size_t n = channel.size() - skipFrames;
    for (size_t i = 0; i < n; ++i) {
        // Hann window suppresses spectral leakage for arbitrary non-bin-centered rates.
        const double w =
            0.5 * (1.0 - std::cos(2.0 * PI * static_cast<double>(i) / static_cast<double>(n - 1U)));
        const double angle = 2.0 * PI * freqHz * static_cast<double>(i) / sampleRateHz;
        const double sample = static_cast<double>(channel[skipFrames + i]) * w;
        re += sample * std::cos(angle);
        im -= sample * std::sin(angle);
    }
    // Hann coherent gain is 0.5; amplitude of A*sin is A/2, so multiply by 4/N.
    return 4.0 * std::hypot(re, im) / static_cast<double>(n);
}

double rmsErrorAgainstSine(const std::vector<float>& channel, double freqHz, double sampleRateHz,
                           size_t skipFrames) {
    // Fit A*cos(wt) + B*sin(wt) by least squares so group-delay phase shift cancels out.
    const size_t n = channel.size() - skipFrames;
    double cSum = 0.0;
    double sSum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double angle = 2.0 * PI * freqHz * static_cast<double>(i) / sampleRateHz;
        const auto x = static_cast<double>(channel[skipFrames + i]);
        cSum += x * std::cos(angle);
        sSum += x * std::sin(angle);
    }
    const double a = 2.0 * cSum / static_cast<double>(n);
    const double b = 2.0 * sSum / static_cast<double>(n);
    double errSq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double angle = 2.0 * PI * freqHz * static_cast<double>(i) / sampleRateHz;
        const double fitted = a * std::cos(angle) + b * std::sin(angle);
        const double diff = static_cast<double>(channel[skipFrames + i]) - fitted;
        errSq += diff * diff;
    }
    return std::sqrt(errSq / static_cast<double>(n));
}

bool near(float a, float b, float tol = 1e-5f) { return std::fabs(a - b) <= tol; }

void testDownmixBalance() {
    TEST("ITU-R BS.775 mono, stereo, quad, 5.1, and 7.1 channel weights and LFE balance");
    float l = 0.0f;
    float r = 0.0f;

    downmixFrame(std::array<float, 1>{0.6f}, {ChannelLayout::Mono}, l, r);
    EXPECT(near(l, 0.6f) && near(r, 0.6f));

    downmixFrame(std::array<float, 2>{0.8f, -0.4f}, {ChannelLayout::Stereo}, l, r);
    EXPECT(near(l, 0.8f) && near(r, -0.4f));

    // Quad: FL, FR, RL, RR
    downmixFrame(std::array<float, 4>{0.0f, 0.0f, 1.0f, 0.0f}, {ChannelLayout::Quad}, l, r);
    EXPECT(near(l, BS775_SURROUND_GAIN) && near(r, 0.0f));
    downmixFrame(std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}, {ChannelLayout::Quad}, l, r);
    EXPECT(near(l, 0.0f) && near(r, BS775_SURROUND_GAIN));

    // 5.1: FL, FR, FC, LFE, RL, RR
    const DownmixOptions s51{ChannelLayout::Surround51, DEFAULT_LFE_GAIN, false};
    downmixFrame(std::array<float, 6>{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}, s51, l, r);
    EXPECT(near(l, 1.0f) && near(r, 0.0f));
    downmixFrame(std::array<float, 6>{0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f}, s51, l, r);
    EXPECT(near(l, BS775_CENTER_GAIN) && near(r, BS775_CENTER_GAIN));
    EXPECT(near(l * l + r * r, 1.0f, 1e-4f)); // constant acoustic power
    downmixFrame(std::array<float, 6>{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}, s51, l, r);
    EXPECT(near(l, DEFAULT_LFE_GAIN) && near(r, DEFAULT_LFE_GAIN));
    // Dropping LFE (lfeGain = 0)
    downmixFrame(std::array<float, 6>{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f},
                 {ChannelLayout::Surround51, 0.0f, false}, l, r);
    EXPECT(near(l, 0.0f) && near(r, 0.0f));
    // Surrounds stay on their side
    downmixFrame(std::array<float, 6>{0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f}, s51, l, r);
    EXPECT(near(l, BS775_SURROUND_GAIN) && near(r, 0.0f));
    downmixFrame(std::array<float, 6>{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f}, s51, l, r);
    EXPECT(near(l, 0.0f) && near(r, BS775_SURROUND_GAIN));
    // Peak clamp and normalizePeak mode
    downmixFrame(std::array<float, 6>{1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f}, s51, l, r);
    EXPECT(near(l, 1.0f) && near(r, 1.0f));
    downmixFrame(std::array<float, 6>{1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                 {ChannelLayout::Surround51, DEFAULT_LFE_GAIN, true}, l, r);
    EXPECT(near(l, 1.0f, 1e-4f) && near(r, 1.0f, 1e-4f));

    // 7.1: FL, FR, FC, LFE, RL, RR, SL, SR
    const DownmixOptions s71{ChannelLayout::Surround71, DEFAULT_LFE_GAIN, false};
    downmixFrame(std::array<float, 8>{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f}, s71, l, r);
    EXPECT(near(l, BS775_SURROUND_GAIN) && near(r, 0.0f));
    downmixFrame(std::array<float, 8>{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f}, s71, l, r);
    EXPECT(near(l, 0.0f) && near(r, BS775_SURROUND_GAIN));

    // NaN / Inf sanitization
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    downmixFrame(std::array<float, 2>{nan, inf}, {ChannelLayout::Stereo}, l, r);
    EXPECT(near(l, 0.0f) && near(r, 0.0f));
}

void testPitchAndAntiAliasing() {
    TEST("pitch accuracy and channel separation across 44.1 / 48 / 88.2 / 96 / 192 / 44.101 kHz");
    constexpr std::array<uint32_t, 6> RATES = {44'100, 48'000, 88'200, 96'000, 192'000, 44'101};
    constexpr double FREQ_L = 1'000.0;
    constexpr double FREQ_R = 2'500.0;
    constexpr float AMP = 0.7f;

    for (const uint32_t rate : RATES) {
        PcmToStereo48k conv;
        EXPECT(conv.configure(rate, {ChannelLayout::Stereo}));
        const size_t inFrames = rate; // 1.0 s
        std::vector<float> input(inFrames * 2U);
        for (size_t i = 0; i < inFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(rate);
            input[i * 2U] = AMP * static_cast<float>(std::sin(2.0 * PI * FREQ_L * t));
            input[i * 2U + 1U] = AMP * static_cast<float>(std::sin(2.0 * PI * FREQ_R * t));
        }

        std::vector<float> outL;
        std::vector<float> outR;
        const size_t blocks = conv.process(input, [&](StereoBlock block) {
            for (size_t f = 0; f < PCM_BLOCK_FRAMES; ++f) {
                outL.push_back(block[f * 2U]);
                outR.push_back(block[f * 2U + 1U]);
            }
        });
        // ~1.0 s at 48 kHz = 200 blocks (199..200 depending on group delay tail)
        EXPECT_TELLING(blocks >= 198U && blocks <= 200U, "rate " << rate << " blocks " << blocks);
        const size_t skip = static_cast<size_t>(conv.groupDelayOutputFrames()) * 3U + 128U;
        const double magL = dftMagnitude(outL, FREQ_L, PCM_OUTPUT_RATE_HZ, skip);
        const double magR = dftMagnitude(outR, FREQ_R, PCM_OUTPUT_RATE_HZ, skip);
        const double bleedL = dftMagnitude(outL, FREQ_R, PCM_OUTPUT_RATE_HZ, skip);
        const double errL = rmsErrorAgainstSine(outL, FREQ_L, PCM_OUTPUT_RATE_HZ, skip);
        const double errR = rmsErrorAgainstSine(outR, FREQ_R, PCM_OUTPUT_RATE_HZ, skip);
        EXPECT_TELLING(std::fabs(magL - AMP) < 0.01, "rate " << rate << " magL=" << magL);
        EXPECT_TELLING(std::fabs(magR - AMP) < 0.01, "rate " << rate << " magR=" << magR);
        EXPECT_TELLING(bleedL < 1e-4, "rate " << rate << " bleedL=" << bleedL);
        // RMS residual < -65 dB relative to 0.7/sqrt(2) (~0.0003)
        EXPECT_TELLING(errL < 5e-4, "rate " << rate << " errL=" << errL);
        EXPECT_TELLING(errR < 5e-4, "rate " << rate << " errR=" << errR);
    }

    TEST("anti-aliasing stops tones above 24 kHz Nyquist when decimating 96 kHz and 192 kHz");
    for (const auto& [rate, highHz] :
         std::array<std::pair<uint32_t, double>, 2>{{{96'000, 35'000.0}, {192'000, 70'000.0}}}) {
        PcmToStereo48k conv;
        EXPECT(conv.configure(rate, {ChannelLayout::Stereo}));
        const size_t inFrames = rate / 2U; // 0.5 s
        std::vector<float> input(inFrames * 2U);
        for (size_t i = 0; i < inFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(rate);
            const float s = 0.8f * static_cast<float>(std::sin(2.0 * PI * highHz * t));
            input[i * 2U] = s;
            input[i * 2U + 1U] = s;
        }
        std::vector<float> outL;
        conv.process(input, [&](StereoBlock block) {
            for (size_t f = 0; f < PCM_BLOCK_FRAMES; ++f) outL.push_back(block[f * 2U]);
        });
        const size_t skip = static_cast<size_t>(conv.groupDelayOutputFrames()) * 3U + 128U;
        float peakAlias = 0.0f;
        for (size_t i = skip; i < outL.size(); ++i) {
            peakAlias = std::max(peakAlias, std::fabs(outL[i]));
        }
        // > 75 dB stopband rejection
        EXPECT_TELLING(peakAlias < 2e-4f, "rate " << rate << " alias peak " << peakAlias);
    }
}

void testDcAndImpulseResponse() {
    TEST("DC unity gain holds to 1e-5 across all sample rates");
    for (const uint32_t rate : {44'100U, 48'000U, 88'200U, 96'000U, 192'000U, 44'101U}) {
        PcmToStereo48k conv;
        EXPECT(conv.configure(rate, {ChannelLayout::Stereo}));
        const size_t inFrames = rate / 5U; // 200 ms
        std::vector<float> input(inFrames * 2U);
        for (size_t i = 0; i < inFrames; ++i) {
            input[i * 2U] = 0.75f;
            input[i * 2U + 1U] = -0.5f;
        }
        std::vector<float> outL;
        std::vector<float> outR;
        conv.process(input, [&](StereoBlock block) {
            for (size_t f = 0; f < PCM_BLOCK_FRAMES; ++f) {
                outL.push_back(block[f * 2U]);
                outR.push_back(block[f * 2U + 1U]);
            }
        });
        const size_t settle = static_cast<size_t>(conv.groupDelayOutputFrames()) * 3U + 64U;
        EXPECT(outL.size() > settle + 100U);
        for (size_t i = settle; i < outL.size(); ++i) {
            EXPECT_TELLING(near(outL[i], 0.75f, 1e-5f), "rate " << rate << " outL=" << outL[i]);
            EXPECT_TELLING(near(outR[i], -0.5f, 1e-5f), "rate " << rate << " outR=" << outR[i]);
        }
    }

    TEST("impulse response is causal, peaks near groupDelayOutputFrames, and preserves area");
    for (const uint32_t rate : {44'100U, 96'000U, 192'000U}) {
        PcmToStereo48k conv;
        EXPECT(conv.configure(rate, {ChannelLayout::Stereo}));
        const size_t impulseAt = 128U;
        const size_t inFrames = rate / 10U;
        std::vector<float> input(inFrames * 2U, 0.0f);
        input[impulseAt * 2U] = 1.0f;
        std::vector<float> outL;
        conv.process(input, [&](StereoBlock block) {
            for (size_t f = 0; f < PCM_BLOCK_FRAMES; ++f) outL.push_back(block[f * 2U]);
        });
        double sum = 0.0;
        size_t peakIdx = 0U;
        float peakVal = -1.0f;
        for (size_t i = 0; i < outL.size(); ++i) {
            sum += outL[i];
            if (outL[i] > peakVal) {
                peakVal = outL[i];
                peakIdx = i;
            }
        }
        const double expectedPeak = static_cast<double>(impulseAt) *
                                        static_cast<double>(PCM_OUTPUT_RATE_HZ) /
                                        static_cast<double>(rate) +
                                    conv.groupDelayOutputFrames();
        const double expectedSum =
            static_cast<double>(PCM_OUTPUT_RATE_HZ) / static_cast<double>(rate);
        EXPECT_TELLING(std::fabs(static_cast<double>(peakIdx) - expectedPeak) <= 2.0,
                       "rate " << rate << " peakIdx=" << peakIdx << " expected=" << expectedPeak);
        EXPECT_TELLING(std::fabs(sum - expectedSum) < 0.01,
                       "rate " << rate << " sum=" << sum << " expected=" << expectedSum);
    }
}

void testChunkingInvarianceAndZeroHotAllocations() {
    TEST("240-frame PcSoundBlock output is invariant to arbitrary input chunk sizes");
    PcmToStereo48k wholeConv;
    EXPECT(wholeConv.configure(44'100U, {ChannelLayout::Surround51}));
    const size_t totalFrames = 4'410U; // 100 ms of 5.1
    std::vector<float> signal(totalFrames * 6U);
    for (size_t f = 0; f < totalFrames; ++f) {
        const double t = static_cast<double>(f) / 44'100.0;
        signal[f * 6U + 0U] = 0.3f * static_cast<float>(std::sin(2.0 * PI * 440.0 * t));
        signal[f * 6U + 1U] = 0.3f * static_cast<float>(std::cos(2.0 * PI * 880.0 * t));
        signal[f * 6U + 2U] = 0.2f * static_cast<float>(std::sin(2.0 * PI * 1200.0 * t));
        signal[f * 6U + 3U] = 0.1f * static_cast<float>(std::sin(2.0 * PI * 60.0 * t));
        signal[f * 6U + 4U] = 0.15f * static_cast<float>(std::sin(2.0 * PI * 300.0 * t));
        signal[f * 6U + 5U] = 0.15f * static_cast<float>(std::cos(2.0 * PI * 500.0 * t));
    }
    std::vector<float> reference;
    wholeConv.process(signal, [&](StereoBlock block) {
        reference.insert(reference.end(), block.begin(), block.end());
    });
    wholeConv.flushWithSilence(
        [&](StereoBlock block) { reference.insert(reference.end(), block.begin(), block.end()); });

    for (const size_t stepFrames : {size_t{1}, size_t{7}, size_t{13}, size_t{127}, size_t{500}}) {
        PcmToStereo48k chunked;
        EXPECT(chunked.configure(44'100U, {ChannelLayout::Surround51}));
        std::vector<float> got;
        for (size_t pos = 0; pos < totalFrames; pos += stepFrames) {
            const size_t n = std::min(stepFrames, totalFrames - pos);
            chunked.process(std::span(signal).subspan(pos * 6U, n * 6U), [&](StereoBlock block) {
                got.insert(got.end(), block.begin(), block.end());
            });
        }
        chunked.flushWithSilence(
            [&](StereoBlock block) { got.insert(got.end(), block.begin(), block.end()); });
        EXPECT_EQ(got.size(), reference.size());
        for (size_t i = 0; i < std::min(got.size(), reference.size()); ++i) {
            EXPECT(near(got[i], reference[i], 1e-6f));
        }
    }

    TEST("zero heap allocations on the hot path across all layouts and resampler modes");
    std::vector<float> buf(size_t{4096} * size_t{8}, 0.25f);
    for (const uint32_t rate : {48'000U, 44'100U, 88'200U, 96'000U, 192'000U, 44'101U}) {
        for (const ChannelLayout layout : {ChannelLayout::Mono, ChannelLayout::Stereo,
                                           ChannelLayout::Surround51, ChannelLayout::Surround71}) {
            PcmToStereo48k conv;
            EXPECT(conv.configure(rate, {layout}));
            const size_t samples = 2048U * channelCount(layout);
            size_t emitted = 0U;
            float sink = 0.0f;

            gAllocs.store(0, std::memory_order_relaxed);
            gCountAllocs.store(true, std::memory_order_release);
            for (int rep = 0; rep < 4; ++rep) {
                emitted += conv.process(std::span(buf).first(samples), [&](StereoBlock block) {
                    sink += block[0] + block[PCM_BLOCK_SAMPLES - 1U];
                });
            }
            conv.flushWithSilence([&](StereoBlock block) { sink += block[0]; });
            conv.reset();
            const uint64_t allocs = gAllocs.load(std::memory_order_acquire);
            gCountAllocs.store(false, std::memory_order_release);

            EXPECT(emitted > 0U);
            EXPECT(std::isfinite(sink));
            EXPECT_EQ(allocs, 0ULL);
        }
    }

    TEST("invalid sample rates are refused cleanly");
    PcmToStereo48k bad;
    EXPECT(!bad.configure(0U));
    EXPECT(!bad.configure(1'000U));
    EXPECT(!bad.configure(1'000'000U));
    EXPECT(!bad.configured());
    EXPECT_EQ(bad.process(buf, [](StereoBlock) {}), size_t{0});
}

} // namespace

int main() {
    return satellite::test::runMain("test_pcm_convert", [] {
        testDownmixBalance();
        testPitchAndAntiAliasing();
        testDcAndImpulseResponse();
        testChunkingInvarianceAndZeroHotAllocations();
    });
}
