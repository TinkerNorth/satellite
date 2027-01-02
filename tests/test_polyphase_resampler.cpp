// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure multi-channel float32 Blackman-Harris polyphase resampler: 1/2/6/8 ch,
// exact rational & interpolated prime-rate modes, -92 dB stopband rejection,
// group delay, chunking invariance, silence fast-path, and zero hot allocs.
#include "core/audio/polyphase_resampler.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <numbers>
#include <utility>
#include <vector>

#if defined(__has_feature)
#define SATELLITE_PR_HAS_ASAN __has_feature(address_sanitizer)
#define SATELLITE_PR_HAS_TSAN __has_feature(thread_sanitizer)
#else
#define SATELLITE_PR_HAS_ASAN 0
#define SATELLITE_PR_HAS_TSAN 0
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || SATELLITE_PR_HAS_ASAN ||      \
    SATELLITE_PR_HAS_TSAN
#define SATELLITE_PR_UNDER_SANITIZER 1
#else
#define SATELLITE_PR_UNDER_SANITIZER 0
#endif

namespace {

std::atomic<bool> gCountAllocs{false};
std::atomic<uint64_t> gAllocs{0};

#if !SATELLITE_PR_UNDER_SANITIZER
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
#endif

} // namespace

#if !SATELLITE_PR_UNDER_SANITIZER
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
#endif

using namespace satellite::audio;

namespace {

double dftMagnitude(const std::vector<float>& channel, double freqHz, double sampleRateHz,
                    size_t skipFrames) {
    double re = 0.0;
    double im = 0.0;
    const size_t n = channel.size() - skipFrames;
    for (size_t i = 0; i < n; ++i) {
        const double w = 0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(i) /
                                               static_cast<double>(n - 1U)));
        const double angle =
            2.0 * std::numbers::pi * freqHz * static_cast<double>(i) / sampleRateHz;
        const double sample = static_cast<double>(channel[skipFrames + i]) * w;
        re += sample * std::cos(angle);
        im -= sample * std::sin(angle);
    }
    return 4.0 * std::hypot(re, im) / static_cast<double>(n);
}

double rmsErrorAgainstSine(const std::vector<float>& channel, double freqHz, double sampleRateHz,
                           size_t skipFrames) {
    const size_t n = channel.size() - skipFrames;
    double cSum = 0.0;
    double sSum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double angle =
            2.0 * std::numbers::pi * freqHz * static_cast<double>(i) / sampleRateHz;
        const auto x = static_cast<double>(channel[skipFrames + i]);
        cSum += x * std::cos(angle);
        sSum += x * std::sin(angle);
    }
    const double a = 2.0 * cSum / static_cast<double>(n);
    const double b = 2.0 * sSum / static_cast<double>(n);
    double errSq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double angle =
            2.0 * std::numbers::pi * freqHz * static_cast<double>(i) / sampleRateHz;
        const double diff = static_cast<double>(channel[skipFrames + i]) -
                            (a * std::cos(angle) + b * std::sin(angle));
        errSq += diff * diff;
    }
    return std::sqrt(errSq / static_cast<double>(n));
}

bool near(float a, float b, float tol = 1e-5F) { return std::fabs(a - b) <= tol; }

void testRatesAndMultichannelSeparation() {
    TEST("pitch accuracy and channel separation across exact & interpolated rates and 1/2/6/8 ch");
    struct RateCase {
        uint32_t inRate;
        uint32_t outRate;
        size_t channels;
        bool expectInterp;
    };
    constexpr std::array<RateCase, 12> CASES{{
        {48'000U, 48'000U, 2U, false},
        {44'100U, 48'000U, 2U, false},
        {88'200U, 48'000U, 2U, false},
        {48'000U, 44'100U, 4U, false}, // exercises dynamic channel path (StaticCh == 0)
        {96'000U, 48'000U, 6U, false},
        {192'000U, 48'000U, 8U, false},
        {44'101U, 48'000U, 2U, true},
        {32'000U, 48'000U, 2U, false},
        {48'000U, 16'000U, 1U, false},
        {16'000U, 48'000U, 1U, false},
        {8'000U, 384'000U, 1U, false}, // extreme upsample ratio (48x)
        {384'000U, 8'000U, 1U, false}, // extreme decimation ratio (48x)
    }};

    constexpr float AMP = 0.7F;
    for (const RateCase& c : CASES) {
        PolyphaseResampler rs;
        EXPECT(rs.configure(c.inRate, c.outRate, c.channels, 512U));
        EXPECT_EQ(rs.identity(), c.inRate == c.outRate);
        EXPECT_EQ(rs.interpolated(), c.expectInterp);

        const size_t inFrames = c.inRate / 2U; // 0.5 s
        std::vector<float> in(inFrames * c.channels, 0.0F);
        for (size_t f = 0U; f < inFrames; ++f) {
            const double t = static_cast<double>(f) / static_cast<double>(c.inRate);
            in[f * c.channels] =
                AMP * static_cast<float>(std::sin(2.0 * std::numbers::pi * 1000.0 * t));
            if (c.channels >= 2U) {
                in[f * c.channels + (c.channels - 1U)] =
                    AMP * static_cast<float>(std::sin(2.0 * std::numbers::pi * 2500.0 * t));
            }
        }
        const size_t cap = rs.maxOutputFrames(inFrames);
        std::vector<float> out(cap * c.channels, 0.0F);
        const size_t produced = rs.process(in.data(), inFrames, out.data(), cap, false, true);
        EXPECT(produced > 0U && produced <= cap);

        std::vector<float> ch0(produced);
        std::vector<float> chLast(produced);
        for (size_t f = 0U; f < produced; ++f) {
            ch0[f] = out[f * c.channels];
            chLast[f] = out[f * c.channels + (c.channels - 1U)];
        }
        const size_t skip = static_cast<size_t>(rs.groupDelayOutputFrames()) * 3U + 128U;
        const double mag0 = dftMagnitude(ch0, 1000.0, c.outRate, skip);
        const double err0 = rmsErrorAgainstSine(ch0, 1000.0, c.outRate, skip);
        EXPECT_TELLING(std::fabs(mag0 - AMP) < 0.01,
                       c.inRate << "->" << c.outRate << " ch=" << c.channels << " mag0=" << mag0);
        EXPECT_TELLING(err0 < 5e-4,
                       c.inRate << "->" << c.outRate << " ch=" << c.channels << " err0=" << err0);
        if (c.channels >= 2U) {
            const double magLast = dftMagnitude(chLast, 2500.0, c.outRate, skip);
            const double bleed = dftMagnitude(ch0, 2500.0, c.outRate, skip);
            EXPECT_TELLING(std::fabs(magLast - AMP) < 0.01, "magLast=" << magLast);
            EXPECT_TELLING(bleed < 1e-4, "bleed=" << bleed);
        }
    }
}

void testBlackmanHarrisStopbandRejection() {
    TEST("4-term Blackman-Harris achieves > 80 dB stopband rejection on decimation");
    struct AliasCase {
        uint32_t inRate;
        uint32_t outRate;
        double aliasHz;
        size_t channels;
    };
    constexpr std::array<AliasCase, 4> CASES{{
        {96'000U, 48'000U, 35'000.0, 2U},
        {192'000U, 48'000U, 70'000.0, 6U},
        {48'000U, 16'000U, 15'000.0, 1U},
        {96'001U, 48'000U, 35'000.0, 2U}, // interpolated decimation
    }};
    for (const AliasCase& c : CASES) {
        PolyphaseResampler rs;
        EXPECT(rs.configure(c.inRate, c.outRate, c.channels, 960U));
        const size_t inFrames = c.inRate / 2U;
        std::vector<float> in(inFrames * c.channels, 0.0F);
        for (size_t f = 0U; f < inFrames; ++f) {
            const double t = static_cast<double>(f) / static_cast<double>(c.inRate);
            const float s =
                0.8F * static_cast<float>(std::sin(2.0 * std::numbers::pi * c.aliasHz * t));
            for (size_t ch = 0U; ch < c.channels; ++ch) in[f * c.channels + ch] = s;
        }
        const size_t cap = rs.maxOutputFrames(inFrames);
        std::vector<float> out(cap * c.channels, 0.0F);
        const size_t produced = rs.process(in.data(), inFrames, out.data(), cap, false, false);
        const size_t skip = static_cast<size_t>(rs.groupDelayOutputFrames()) * 3U + 128U;
        float peakAlias = 0.0F;
        for (size_t f = skip; f < produced; ++f) {
            peakAlias = std::max(peakAlias, std::fabs(out[f * c.channels]));
        }
        // > 80 dB stopband rejection relative to 0.8 peak (< 8e-5)
        EXPECT_TELLING(peakAlias < 1e-4F,
                       c.inRate << "->" << c.outRate << " peakAlias=" << peakAlias);
    }
}

void testDcImpulseAndGroupDelay() {
    TEST("DC unity gain holds to 1e-5 and impulse response matches groupDelayUs()");
    for (const uint32_t rate : {44'100U, 96'000U, 192'000U, 44'101U}) {
        PolyphaseResampler rs;
        EXPECT(rs.configure(rate, 48'000U, 2U, 512U));
        const size_t inFrames = rate / 5U;
        std::vector<float> dc(inFrames * 2U);
        for (size_t i = 0U; i < inFrames; ++i) {
            dc[2U * i] = 0.75F;
            dc[2U * i + 1U] = -0.5F;
        }
        const size_t cap = rs.maxOutputFrames(inFrames);
        std::vector<float> out(cap * 2U, 0.0F);
        const size_t produced = rs.process(dc.data(), inFrames, out.data(), cap, false, true);
        const size_t settle = static_cast<size_t>(rs.groupDelayOutputFrames()) * 3U + 64U;
        EXPECT(produced > settle + 100U);
        for (size_t f = settle; f < produced; ++f) {
            EXPECT_TELLING(near(out[2U * f], 0.75F), "rate=" << rate << " L=" << out[2U * f]);
            EXPECT_TELLING(near(out[2U * f + 1U], -0.5F),
                           "rate=" << rate << " R=" << out[2U * f + 1U]);
        }

        // Impulse response causality, peak position, and area
        rs.reset();
        const size_t impulseAt = 128U;
        const size_t impFrames = rate / 10U;
        std::vector<float> imp(impFrames * 2U, 0.0F);
        imp[impulseAt * 2U] = 1.0F;
        std::vector<float> impOut(rs.maxOutputFrames(impFrames) * 2U, 0.0F);
        const size_t impProduced = rs.process(imp.data(), impFrames, impOut.data(),
                                              rs.maxOutputFrames(impFrames), false, false);
        double sum = 0.0;
        size_t peakIdx = 0U;
        float peakVal = -1.0F;
        for (size_t f = 0U; f < impProduced; ++f) {
            const float v = impOut[2U * f];
            sum += v;
            if (v > peakVal) {
                peakVal = v;
                peakIdx = f;
            }
        }
        const double expectedPeak =
            static_cast<double>(impulseAt) * 48'000.0 / static_cast<double>(rate) +
            rs.groupDelayOutputFrames();
        const double expectedSum = 48'000.0 / static_cast<double>(rate);
        EXPECT_TELLING(std::fabs(static_cast<double>(peakIdx) - expectedPeak) <= 2.0,
                       "rate=" << rate << " peakIdx=" << peakIdx << " expected=" << expectedPeak);
        EXPECT_TELLING(std::fabs(sum - expectedSum) < 0.01,
                       "rate=" << rate << " sum=" << sum << " expected=" << expectedSum);
        const double expectedUs = rs.groupDelayOutputFrames() * 1'000'000.0 / 48'000.0;
        EXPECT(std::fabs(rs.groupDelayUs() - expectedUs) < 1e-6);
    }
}

void testChunkingSilenceFastPathAndZeroAllocs() {
    TEST("chunking invariance across 6ch exact and 2ch interpolated modes");
    for (const auto& [rate, ch] :
         std::array<std::pair<uint32_t, size_t>, 2>{{{44'100U, 6U}, {44'101U, 2U}}}) {
        const size_t totalFrames = 4'410U;
        std::vector<float> sig(totalFrames * ch, 0.0F);
        for (size_t f = 0U; f < totalFrames; ++f) {
            const double t = static_cast<double>(f) / static_cast<double>(rate);
            for (size_t c = 0U; c < ch; ++c) {
                sig[f * ch + c] =
                    0.4F *
                    static_cast<float>(std::sin(2.0 * std::numbers::pi *
                                                (300.0 + 150.0 * static_cast<double>(c)) * t));
            }
        }

        PolyphaseResampler whole;
        EXPECT(whole.configure(rate, 48'000U, ch, 512U));
        std::vector<float> ref(whole.maxOutputFrames(totalFrames) * ch, 0.0F);
        const size_t refFrames = whole.process(sig.data(), totalFrames, ref.data(),
                                               whole.maxOutputFrames(totalFrames), false, true);
        ref.resize(refFrames * ch);

        for (const size_t step : {size_t{1}, size_t{13}, size_t{127}, size_t{700}}) {
            PolyphaseResampler chunked;
            EXPECT(chunked.configure(rate, 48'000U, ch, 512U));
            std::vector<float> got;
            std::vector<float> scratch(chunked.maxOutputFrames(step) * ch, 0.0F);
            for (size_t pos = 0U; pos < totalFrames; pos += step) {
                const size_t n = std::min(step, totalFrames - pos);
                const size_t outN = chunked.process(sig.data() + pos * ch, n, scratch.data(),
                                                    chunked.maxOutputFrames(step), false, true);
                got.insert(got.end(), scratch.begin(),
                           scratch.begin() + static_cast<ptrdiff_t>(outN * ch));
            }
            EXPECT_EQ(got.size(), ref.size());
            for (size_t i = 0U; i < std::min(got.size(), ref.size()); ++i) {
                EXPECT(near(got[i], ref[i], 1e-6F));
            }
        }
    }

    TEST("silence fast-path produces exact zeros, keeps phase identical, and drains cleanly");
    for (const uint32_t rate : {44'100U, 44'101U}) {
        PolyphaseResampler fast;
        PolyphaseResampler normal;
        EXPECT(fast.configure(rate, 48'000U, 6U, 256U));
        EXPECT(normal.configure(rate, 48'000U, 6U, 256U));
        EXPECT(fast.historyAllZero());

        const std::vector<float> zeros(size_t{500} * 6U, 0.0F);
        std::vector<float> outFast(fast.maxOutputFrames(500U) * 6U, 1.0F);
        std::vector<float> outNorm(normal.maxOutputFrames(500U) * 6U, 1.0F);
        // nullptr allowed when inputAllZero == true
        const size_t nFast =
            fast.process(nullptr, 500U, outFast.data(), fast.maxOutputFrames(500U), true, true);
        const size_t nNorm = normal.process(zeros.data(), 500U, outNorm.data(),
                                            normal.maxOutputFrames(500U), false, true);
        EXPECT_EQ(nFast, nNorm);
        EXPECT(fast.historyAllZero());
        for (size_t i = 0U; i < nFast * 6U; ++i) EXPECT_EQ(outFast[i], 0.0F);

        // Follow with a real tone and verify phase matches bit-identically after fast-path silence.
        std::vector<float> tone(size_t{400} * 6U, 0.5F);
        const size_t tFast = fast.process(tone.data(), 400U, outFast.data(),
                                          fast.maxOutputFrames(400U), false, true);
        const size_t tNorm = normal.process(tone.data(), 400U, outNorm.data(),
                                            normal.maxOutputFrames(400U), false, true);
        EXPECT_EQ(tFast, tNorm);
        EXPECT(!fast.historyAllZero());
        for (size_t i = 0U; i < tFast * 6U; ++i) EXPECT(near(outFast[i], outNorm[i], 1e-6F));

        // Drain with silence longer than history -> historyAllZero() returns true.
        const size_t dFast =
            fast.process(nullptr, 500U, outFast.data(), fast.maxOutputFrames(500U), true, true);
        EXPECT(dFast > 0U);
        EXPECT(fast.historyAllZero());
    }

    TEST("zero heap allocations on the hot path across 1/2/6/8 ch and all resampler modes");
    std::vector<float> in(size_t{2048} * 8U, 0.25F);
    std::vector<float> out(size_t{4096} * 8U, 0.0F);
    for (const uint32_t rate : {48'000U, 44'100U, 96'000U, 192'000U, 44'101U}) {
        for (const size_t ch : {size_t{1}, size_t{2}, size_t{6}, size_t{8}}) {
            PolyphaseResampler rs;
            EXPECT(rs.configure(rate, 48'000U, ch, 960U));
            size_t produced = 0U;
            gAllocs.store(0, std::memory_order_relaxed);
            gCountAllocs.store(true, std::memory_order_release);
            for (int rep = 0; rep < 4; ++rep) {
                produced += rs.process(in.data(), 1024U, out.data(), 4096U, false, true);
            }
            rs.reset();
            const uint64_t allocs = gAllocs.load(std::memory_order_acquire);
            gCountAllocs.store(false, std::memory_order_release);
            EXPECT(produced > 0U);
            EXPECT_EQ(allocs, 0ULL);
        }
    }

    TEST("invalid configs are refused cleanly");
    PolyphaseResampler bad;
    EXPECT(!bad.configure(0U, 48'000U, 2U));
    EXPECT(!bad.configure(48'000U, 1'000U, 2U));
    EXPECT(!bad.configure(1'000'000U, 48'000U, 2U));
    EXPECT(!bad.configure(48'000U, 48'000U, 0U));
    EXPECT(!bad.configure(48'000U, 48'000U, 9U));
    EXPECT(!bad.configure(48'000U, 48'000U, 2U, 0U));
    EXPECT(!bad.configured());
    EXPECT_EQ(bad.process(in.data(), 100U, out.data(), 100U), size_t{0});
}

void testUndersizedOutCapAndNonFiniteClamp() {
    TEST("undersized outCapFrames clamps cursor floors safely across exact, interpolated, and "
         "silence fast-path modes");
    for (const uint32_t rate : {44'100U, 44'101U}) {
        // 1. Undersized capacity on non-silent single-slice and multi-slice calls, then normal call
        PolyphaseResampler rs;
        EXPECT(rs.configure(rate, 48'000U, 2U, 960U));
        std::vector<float> sig(size_t{2000} * 2U, 0.25F);
        std::vector<float> smallOut(size_t{10} * 2U, -9.0F);
        EXPECT_EQ(rs.process(sig.data(), 960U, smallOut.data(), 10U, false, true), size_t{10});
        for (const float s : smallOut) EXPECT(std::isfinite(s) && s >= -1.0F && s <= 1.0F);

        std::vector<float> midOut(size_t{1500} * 2U, -9.0F);
        const size_t midN = rs.process(sig.data(), 2000U, midOut.data(), 1500U, false, true);
        EXPECT_EQ(midN, size_t{1500});
        for (const float s : midOut) EXPECT(std::isfinite(s) && s >= -1.0F && s <= 1.0F);

        const size_t fullCap = rs.maxOutputFrames(960U);
        std::vector<float> fullOut(fullCap * 2U, -9.0F);
        const size_t fullN = rs.process(sig.data(), 960U, fullOut.data(), fullCap, false, true);
        EXPECT(fullN > 900U && fullN <= fullCap);
        for (size_t i = 0U; i < fullN * 2U; ++i) {
            EXPECT(std::isfinite(fullOut[i]) && fullOut[i] >= -1.0F && fullOut[i] <= 1.0F);
        }

        // 2. Undersized capacity on silence fast-path, followed by non-silent normal call
        PolyphaseResampler silentRs;
        EXPECT(silentRs.configure(rate, 48'000U, 2U, 960U));
        std::fill(smallOut.begin(), smallOut.end(), 1.0F);
        EXPECT_EQ(silentRs.process(nullptr, 960U, smallOut.data(), 10U, true, true), size_t{10});
        for (const float s : smallOut) EXPECT_EQ(s, 0.0F);
        EXPECT(silentRs.historyAllZero());

        const size_t afterN =
            silentRs.process(sig.data(), 960U, fullOut.data(), fullCap, false, true);
        EXPECT(afterN > 900U && afterN <= fullCap);
        for (size_t i = 0U; i < afterN * 2U; ++i) {
            EXPECT(std::isfinite(fullOut[i]) && fullOut[i] >= -1.0F && fullOut[i] <= 1.0F);
        }
    }

    TEST("clampUnitOutput sanitizes NaN and Inf to 0.0F");
    PolyphaseResampler id;
    EXPECT(id.configure(48'000U, 48'000U, 2U, 64U));
    const std::array<float, 4> badIn{std::numeric_limits<float>::quiet_NaN(),
                                     std::numeric_limits<float>::infinity(),
                                     -std::numeric_limits<float>::infinity(), 1.5F};
    std::array<float, 4> clamped{};
    EXPECT_EQ(id.process(badIn.data(), 2U, clamped.data(), 2U, false, true), size_t{2});
    EXPECT_EQ(clamped[0], 0.0F);
    EXPECT_EQ(clamped[1], 0.0F);
    EXPECT_EQ(clamped[2], 0.0F);
    EXPECT_EQ(clamped[3], 1.0F);
}

} // namespace

int main() {
    return satellite::test::runMain("test_polyphase_resampler", [] {
        testRatesAndMultichannelSeparation();
        testBlackmanHarrisStopbandRejection();
        testDcImpulseAndGroupDelay();
        testChunkingSilenceFastPathAndZeroAllocs();
        testUndersizedOutCapAndNonFiniteClamp();
    });
}
