// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/audio/polyphase_resampler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>
#include <numeric>
#include <type_traits>

namespace satellite::audio {

namespace {

constexpr size_t BASE_TAPS_PER_PHASE = 32U;
constexpr uint32_t MAX_EXACT_PHASES = 1024U;
constexpr size_t INTERP_PHASES = 256U;
constexpr double CUTOFF_FRACTION = 0.90;

float clampUnit(float v) noexcept {
    if (v > 1.0F) return 1.0F;
    if (v < -1.0F) return -1.0F;
    return v;
}

bool spanAllZero(const float* samples, size_t count) noexcept {
    for (size_t i = 0U; i < count; ++i) {
        if (samples[i] != 0.0F) return false;
    }
    return true;
}

// 4-term Blackman-Harris window (~-92 dB sidelobes).
double blackmanHarris(size_t index, size_t length) noexcept {
    if (length <= 1U) return 1.0;
    const double t =
        2.0 * std::numbers::pi * static_cast<double>(index) / static_cast<double>(length - 1U);
    return 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2.0 * t) -
           0.01168 * std::cos(3.0 * t);
}

// Builds phase-major taps in ascending chronological order so `branch[k]` and
// `work[baseFrame + k]` walk forward contiguously during FIR convolution.
void buildPrototypePhases(size_t phases, size_t phasesToStore, size_t tapsPerPhase, double cutoff,
                          std::vector<float>& outTaps) {
    const size_t protoLen = tapsPerPhase * phases;
    const double center = static_cast<double>(protoLen - 1U) * 0.5;
    std::vector<double> proto(protoLen, 0.0);
    for (size_t i = 0U; i < protoLen; ++i) {
        const double x = static_cast<double>(i) - center;
        const double arg = 2.0 * std::numbers::pi * cutoff * x;
        const double sinc = (x == 0.0) ? (2.0 * cutoff) : (std::sin(arg) / (std::numbers::pi * x));
        proto[i] = sinc * blackmanHarris(i, protoLen);
    }

    outTaps.assign(phasesToStore * tapsPerPhase, 0.0F);
    for (size_t p = 0U; p < phasesToStore; ++p) {
        double sum = 0.0;
        for (size_t k = 0U; k < tapsPerPhase; ++k) {
            const size_t t = (tapsPerPhase - 1U) - k;
            const size_t protoIndex = p + t * phases;
            const double val = (protoIndex < protoLen) ? proto[protoIndex] : 0.0;
            sum += val;
            outTaps[p * tapsPerPhase + k] = static_cast<float>(val);
        }
        if (std::abs(sum) > 1e-12) {
            const double inv = 1.0 / sum;
            for (size_t k = 0U; k < tapsPerPhase; ++k) {
                outTaps[p * tapsPerPhase + k] =
                    static_cast<float>(static_cast<double>(outTaps[p * tapsPerPhase + k]) * inv);
            }
        }
    }
}

// StaticCh > 0 gives compile-time channel bounds (1/2/6/8) so the inner channel
// loop unrolls into registers and auto-vectorises without strided gathers.
template <size_t StaticCh>
size_t runExactLoop(const float* work, const float* taps, size_t tapsPerPhase, size_t dynChannels,
                    int64_t l, int64_t m, int64_t limit, int64_t& exactPos, float* outPcm,
                    size_t outCapFrames, bool clampOutput) noexcept {
    const size_t ch = (StaticCh != 0U) ? StaticCh : dynChannels;
    const size_t histFrames = tapsPerPhase - 1U;
    size_t produced = 0U;
    while (exactPos < limit && produced < outCapFrames) {
        const auto phase = static_cast<size_t>(exactPos % l);
        const auto baseFrame = static_cast<size_t>(exactPos / l) - histFrames;
        const float* const branch = taps + phase * tapsPerPhase;
        const float* const base = work + baseFrame * ch;
        std::array<float, (StaticCh != 0U) ? StaticCh : RESAMPLER_MAX_CHANNELS> acc{};
        for (size_t k = 0U; k < tapsPerPhase; ++k) {
            const float coeff = branch[k];
            const float* const frame = base + k * ch;
            for (size_t c = 0U; c < ch; ++c) acc[c] += coeff * frame[c];
        }
        float* const dst = outPcm + produced * ch;
        for (size_t c = 0U; c < ch; ++c) dst[c] = clampOutput ? clampUnit(acc[c]) : acc[c];
        ++produced;
        exactPos += m;
    }
    return produced;
}

template <size_t StaticCh>
size_t runInterpLoop(const float* work, const float* taps, size_t tapsPerPhase, size_t tablePhases,
                     size_t dynChannels, int64_t avail, double fracStep, double& fracPos,
                     float* outPcm, size_t outCapFrames, bool clampOutput) noexcept {
    const size_t ch = (StaticCh != 0U) ? StaticCh : dynChannels;
    const size_t histFrames = tapsPerPhase - 1U;
    size_t produced = 0U;
    while (static_cast<int64_t>(fracPos) < avail && produced < outCapFrames) {
        const auto newest = static_cast<size_t>(fracPos);
        const double alpha = fracPos - static_cast<double>(newest);
        const double scaled = alpha * static_cast<double>(tablePhases);
        const size_t p0 = std::min(static_cast<size_t>(scaled), tablePhases - 1U);
        const auto w1 = static_cast<float>(scaled - static_cast<double>(p0));
        const float w0 = 1.0F - w1;
        const float* const b0 = taps + p0 * tapsPerPhase;
        const float* const b1 = taps + (p0 + 1U) * tapsPerPhase;
        const float* const base = work + (newest - histFrames) * ch;
        std::array<float, (StaticCh != 0U) ? StaticCh : RESAMPLER_MAX_CHANNELS> acc{};
        for (size_t k = 0U; k < tapsPerPhase; ++k) {
            const float coeff = w0 * b0[k] + w1 * b1[k];
            const float* const frame = base + k * ch;
            for (size_t c = 0U; c < ch; ++c) acc[c] += coeff * frame[c];
        }
        float* const dst = outPcm + produced * ch;
        for (size_t c = 0U; c < ch; ++c) dst[c] = clampOutput ? clampUnit(acc[c]) : acc[c];
        ++produced;
        fracPos += fracStep;
    }
    return produced;
}

template <typename Fn> size_t dispatchChannels(size_t ch, Fn&& fn) noexcept {
    switch (ch) {
    case 1U:
        return fn(std::integral_constant<size_t, 1U>{});
    case 2U:
        return fn(std::integral_constant<size_t, 2U>{});
    case 6U:
        return fn(std::integral_constant<size_t, 6U>{});
    case 8U:
        return fn(std::integral_constant<size_t, 8U>{});
    default:
        return fn(std::integral_constant<size_t, 0U>{});
    }
}

} // namespace

bool PolyphaseResampler::configure(uint32_t inRateHz, uint32_t outRateHz, size_t channels,
                                   size_t maxSliceFrames) {
    configured_ = false;
    if (inRateHz < RESAMPLER_MIN_RATE_HZ || inRateHz > RESAMPLER_MAX_RATE_HZ ||
        outRateHz < RESAMPLER_MIN_RATE_HZ || outRateHz > RESAMPLER_MAX_RATE_HZ || channels == 0U ||
        channels > RESAMPLER_MAX_CHANNELS || maxSliceFrames == 0U) {
        return false;
    }

    inRateHz_ = inRateHz;
    outRateHz_ = outRateHz;
    channels_ = channels;
    maxSliceFrames_ = maxSliceFrames;

    const uint32_t g = std::gcd(inRateHz, outRateHz);
    const uint32_t l = outRateHz / g;
    const uint32_t m = inRateHz / g;

    taps_.clear();
    history_.clear();
    work_.clear();

    if (l == 1U && m == 1U) {
        mode_ = Mode::Identity;
        l_ = 1U;
        m_ = 1U;
        tapsPerPhase_ = 0U;
        tablePhases_ = 0U;
        fracStep_ = 1.0;
        groupDelayFrames_ = 0.0;
        groupDelayUs_ = 0.0;
    } else {
        mode_ = (l <= MAX_EXACT_PHASES) ? Mode::ExactPolyphase : Mode::InterpolatedPolyphase;
        buildFilter(l, m);
        const size_t histFrames = tapsPerPhase_ - 1U;
        history_.assign(histFrames * channels_, 0.0F);
        work_.assign((histFrames + maxSliceFrames_) * channels_, 0.0F);
    }

    configured_ = true;
    reset();
    return true;
}

void PolyphaseResampler::buildFilter(uint32_t l, uint32_t m) {
    if (mode_ == Mode::ExactPolyphase) {
        l_ = l;
        m_ = m;
        const size_t decimationScale = (m > l) ? ((static_cast<size_t>(m) + l - 1U) / l) : 1U;
        tapsPerPhase_ = BASE_TAPS_PER_PHASE * decimationScale;
        tablePhases_ = l;
        fracStep_ = static_cast<double>(m) / static_cast<double>(l);
        const double cutoff = CUTOFF_FRACTION * 0.5 / static_cast<double>(std::max(l, m));
        buildPrototypePhases(l, l, tapsPerPhase_, cutoff, taps_);
        const double protoCenter = static_cast<double>(tapsPerPhase_ * l - 1U) * 0.5;
        groupDelayFrames_ = protoCenter / static_cast<double>(m);
    } else {
        l_ = 1U;
        m_ = 1U;
        fracStep_ = static_cast<double>(inRateHz_) / static_cast<double>(outRateHz_);
        const size_t decimationScale =
            (inRateHz_ > outRateHz_) ? static_cast<size_t>(std::ceil(fracStep_)) : 1U;
        tapsPerPhase_ = BASE_TAPS_PER_PHASE * decimationScale;
        tablePhases_ = INTERP_PHASES;
        const double maxRateRatio = std::max(1.0, fracStep_);
        const double cutoff =
            CUTOFF_FRACTION * 0.5 / (static_cast<double>(INTERP_PHASES) * maxRateRatio);
        // Store INTERP_PHASES + 1 branches so linear interpolation between p and p+1 never wraps.
        buildPrototypePhases(INTERP_PHASES, INTERP_PHASES + 1U, tapsPerPhase_, cutoff, taps_);
        const double protoCenter = static_cast<double>(tapsPerPhase_ * INTERP_PHASES - 1U) * 0.5;
        groupDelayFrames_ = protoCenter / (static_cast<double>(INTERP_PHASES) * fracStep_);
    }
    groupDelayUs_ = groupDelayFrames_ * 1'000'000.0 / static_cast<double>(outRateHz_);
}

void PolyphaseResampler::reset() noexcept {
    std::fill(history_.begin(), history_.end(), 0.0F);
    const size_t histFrames = (tapsPerPhase_ > 0U) ? (tapsPerPhase_ - 1U) : 0U;
    exactPos_ = static_cast<int64_t>(histFrames) * static_cast<int64_t>(l_);
    fracPos_ = static_cast<double>(histFrames);
    historyAllZero_ = true;
}

size_t PolyphaseResampler::maxOutputFrames(size_t inFrames) const noexcept {
    if (!configured_ || inFrames == 0U) return 0U;
    if (mode_ == Mode::Identity) return inFrames;
    if (mode_ == Mode::ExactPolyphase) {
        return (inFrames * static_cast<size_t>(l_)) / static_cast<size_t>(m_) + 1U;
    }
    return (inFrames * static_cast<size_t>(outRateHz_)) / static_cast<size_t>(inRateHz_) + 2U;
}

size_t PolyphaseResampler::process(const float* inPcm, size_t inFrames, float* outPcm,
                                   size_t outCapFrames, bool inputAllZero,
                                   bool clampUnitOutput) noexcept {
    if (!configured_ || inFrames == 0U || outPcm == nullptr || outCapFrames == 0U) return 0U;

    if (mode_ == Mode::Identity) {
        const size_t n = std::min(inFrames, outCapFrames);
        const size_t samples = n * channels_;
        if (inputAllZero || inPcm == nullptr) {
            std::fill_n(outPcm, samples, 0.0F);
        } else if (clampUnitOutput) {
            for (size_t i = 0U; i < samples; ++i) outPcm[i] = clampUnit(inPcm[i]);
        } else {
            std::memcpy(outPcm, inPcm, samples * sizeof(float));
        }
        return n;
    }

    size_t offset = 0U;
    size_t totalOut = 0U;
    while (offset < inFrames && totalOut < outCapFrames) {
        const size_t slice = std::min(maxSliceFrames_, inFrames - offset);
        const float* const sliceIn = (inPcm == nullptr) ? nullptr : inPcm + offset * channels_;
        float* const sliceOut = outPcm + totalOut * channels_;
        totalOut += processSlice(sliceIn, slice, sliceOut, outCapFrames - totalOut, inputAllZero,
                                 clampUnitOutput);
        offset += slice;
    }
    return totalOut;
}

size_t PolyphaseResampler::processSlice(const float* inPcm, size_t sliceFrames, float* outPcm,
                                        size_t outCapFrames, bool inputAllZero,
                                        bool clampUnitOutput) noexcept {
    const size_t histFrames = tapsPerPhase_ - 1U;
    const int64_t avail = static_cast<int64_t>(histFrames) + static_cast<int64_t>(sliceFrames);

    if (inputAllZero && historyAllZero_) {
        size_t produced = 0U;
        if (mode_ == Mode::ExactPolyphase) {
            const auto l = static_cast<int64_t>(l_);
            const auto m = static_cast<int64_t>(m_);
            const int64_t limit = avail * l;
            if (exactPos_ < limit) {
                produced =
                    std::min(static_cast<size_t>((limit - 1 - exactPos_) / m + 1), outCapFrames);
                exactPos_ += static_cast<int64_t>(produced) * m;
            }
            exactPos_ -= static_cast<int64_t>(sliceFrames) * l;
        } else {
            while (static_cast<int64_t>(fracPos_) < avail && produced < outCapFrames) {
                ++produced;
                fracPos_ += fracStep_;
            }
            fracPos_ -= static_cast<double>(sliceFrames);
        }
        std::fill_n(outPcm, produced * channels_, 0.0F);
        return produced;
    }

    if (histFrames > 0U) {
        std::memcpy(work_.data(), history_.data(), histFrames * channels_ * sizeof(float));
    }
    if (inputAllZero || inPcm == nullptr) {
        std::fill_n(work_.data() + histFrames * channels_, sliceFrames * channels_, 0.0F);
    } else {
        std::memcpy(work_.data() + histFrames * channels_, inPcm,
                    sliceFrames * channels_ * sizeof(float));
    }

    size_t produced = 0U;
    if (mode_ == Mode::ExactPolyphase) {
        const auto l = static_cast<int64_t>(l_);
        const auto m = static_cast<int64_t>(m_);
        const int64_t limit = avail * l;
        produced = dispatchChannels(channels_, [&](auto chTag) noexcept {
            return runExactLoop<decltype(chTag)::value>(work_.data(), taps_.data(), tapsPerPhase_,
                                                        channels_, l, m, limit, exactPos_, outPcm,
                                                        outCapFrames, clampUnitOutput);
        });
        exactPos_ -= static_cast<int64_t>(sliceFrames) * l;
    } else {
        produced = dispatchChannels(channels_, [&](auto chTag) noexcept {
            return runInterpLoop<decltype(chTag)::value>(
                work_.data(), taps_.data(), tapsPerPhase_, tablePhases_, channels_, avail,
                fracStep_, fracPos_, outPcm, outCapFrames, clampUnitOutput);
        });
        fracPos_ -= static_cast<double>(sliceFrames);
    }

    if (histFrames > 0U) {
        std::memcpy(history_.data(), work_.data() + sliceFrames * channels_,
                    histFrames * channels_ * sizeof(float));
        historyAllZero_ = (inputAllZero && sliceFrames >= histFrames) ||
                          spanAllZero(history_.data(), history_.size());
    } else {
        historyAllZero_ = true;
    }
    return produced;
}

template <typename Fn> size_t dispatchChannels(size_t ch, Fn&& fn) noexcept {
    switch (ch) {
    case 1U:
        return fn(std::integral_constant<size_t, 1U>{});
    case 2U:
        return fn(std::integral_constant<size_t, 2U>{});
    case 6U:
        return fn(std::integral_constant<size_t, 6U>{});
    case 8U:
        return fn(std::integral_constant<size_t, 8U>{});
    default:
        return fn(std::integral_constant<size_t, 0U>{});
    }
}

} // namespace satellite::audio
