// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/audio/pcm_convert.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace satellite::audio {

namespace {

constexpr size_t BASE_TAPS_PER_PHASE = 32U;
constexpr uint32_t MAX_EXACT_PHASES = 1024U;
constexpr size_t INTERP_PHASES = 256U;
constexpr double CUTOFF_FRACTION = 0.90;
constexpr double PI = 3.14159265358979323846;

float sanitize(float sample) noexcept { return std::isfinite(sample) ? sample : 0.0f; }

float clampSample(float sample) noexcept {
    if (!std::isfinite(sample)) return 0.0f;
    return std::clamp(sample, -1.0f, 1.0f);
}

// 4-term Blackman-Harris window (~-92 dB sidelobes).
double blackmanHarris(size_t index, size_t length) noexcept {
    if (length <= 1U) return 1.0;
    const double t = 2.0 * PI * static_cast<double>(index) / static_cast<double>(length - 1U);
    return 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2.0 * t) -
           0.01168 * std::cos(3.0 * t);
}

void buildPrototypePhases(size_t phases, size_t phasesToStore, size_t tapsPerPhase, double cutoff,
                          std::vector<float>& outTaps) {
    const size_t protoLen = tapsPerPhase * phases;
    const double center = static_cast<double>(protoLen - 1U) * 0.5;
    std::vector<double> proto(protoLen, 0.0);
    for (size_t i = 0U; i < protoLen; ++i) {
        const double x = static_cast<double>(i) - center;
        const double arg = 2.0 * PI * cutoff * x;
        const double sinc = (x == 0.0) ? (2.0 * cutoff) : (std::sin(arg) / (PI * x));
        proto[i] = sinc * blackmanHarris(i, protoLen);
    }

    outTaps.assign(phasesToStore * tapsPerPhase, 0.0f);
    for (size_t p = 0U; p < phasesToStore; ++p) {
        double sum = 0.0;
        for (size_t t = 0U; t < tapsPerPhase; ++t) {
            const size_t protoIndex = p + t * phases;
            const double val = (protoIndex < protoLen) ? proto[protoIndex] : 0.0;
            sum += val;
            outTaps[p * tapsPerPhase + t] = static_cast<float>(val);
        }
        // Normalize each polyphase branch so DC gain is exact unity on every phase.
        if (std::abs(sum) > 1e-12) {
            const double inv = 1.0 / sum;
            for (size_t t = 0U; t < tapsPerPhase; ++t) {
                outTaps[p * tapsPerPhase + t] =
                    static_cast<float>(static_cast<double>(outTaps[p * tapsPerPhase + t]) * inv);
            }
        }
    }
}

} // namespace

void downmixFrame(std::span<const float> inFrame, const DownmixOptions& options, float& outLeft,
                  float& outRight) noexcept {
    const size_t needed = channelCount(options.layout);
    if (inFrame.size() < needed) {
        outLeft = 0.0f;
        outRight = 0.0f;
        return;
    }

    const float lfeGain = std::clamp(sanitize(options.lfeGain), 0.0f, 1.0f);
    float left = 0.0f;
    float right = 0.0f;
    float norm = 1.0f;

    switch (options.layout) {
    case ChannelLayout::Mono: {
        const float mono = sanitize(inFrame[0]);
        left = mono;
        right = mono;
        break;
    }
    case ChannelLayout::Stereo:
        left = sanitize(inFrame[0]);
        right = sanitize(inFrame[1]);
        break;
    case ChannelLayout::Quad:
        left = sanitize(inFrame[0]) + BS775_SURROUND_GAIN * sanitize(inFrame[2]);
        right = sanitize(inFrame[1]) + BS775_SURROUND_GAIN * sanitize(inFrame[3]);
        norm = 1.0f + BS775_SURROUND_GAIN;
        break;
    case ChannelLayout::Surround51: {
        const float fl = sanitize(inFrame[0]);
        const float fr = sanitize(inFrame[1]);
        const float fc = sanitize(inFrame[2]);
        const float lfe = sanitize(inFrame[3]);
        const float rl = sanitize(inFrame[4]);
        const float rr = sanitize(inFrame[5]);
        left = fl + BS775_CENTER_GAIN * fc + BS775_SURROUND_GAIN * rl + lfeGain * lfe;
        right = fr + BS775_CENTER_GAIN * fc + BS775_SURROUND_GAIN * rr + lfeGain * lfe;
        norm = 1.0f + BS775_CENTER_GAIN + BS775_SURROUND_GAIN + lfeGain;
        break;
    }
    case ChannelLayout::Surround71: {
        const float fl = sanitize(inFrame[0]);
        const float fr = sanitize(inFrame[1]);
        const float fc = sanitize(inFrame[2]);
        const float lfe = sanitize(inFrame[3]);
        const float rl = sanitize(inFrame[4]);
        const float rr = sanitize(inFrame[5]);
        const float sl = sanitize(inFrame[6]);
        const float sr = sanitize(inFrame[7]);
        left = fl + BS775_CENTER_GAIN * fc + BS775_SURROUND_GAIN * (rl + sl) + lfeGain * lfe;
        right = fr + BS775_CENTER_GAIN * fc + BS775_SURROUND_GAIN * (rr + sr) + lfeGain * lfe;
        norm = 1.0f + BS775_CENTER_GAIN + 2.0f * BS775_SURROUND_GAIN + lfeGain;
        break;
    }
    }

    if (options.normalizePeak && norm > 1.0f) {
        const float scale = 1.0f / norm;
        left *= scale;
        right *= scale;
    }
    outLeft = clampSample(left);
    outRight = clampSample(right);
}

bool PcmToStereo48k::configure(uint32_t inputRateHz, DownmixOptions options) {
    if (inputRateHz < MIN_INPUT_RATE_HZ || inputRateHz > MAX_INPUT_RATE_HZ) {
        configured_ = false;
        return false;
    }
    options_ = options;
    options_.lfeGain = std::clamp(sanitize(options.lfeGain), 0.0f, 1.0f);
    inputRateHz_ = inputRateHz;

    const uint32_t g = std::gcd(inputRateHz, PCM_OUTPUT_RATE_HZ);
    const uint32_t l = PCM_OUTPUT_RATE_HZ / g;
    const uint32_t m = inputRateHz / g;

    taps_.clear();
    history_.clear();
    work_.clear();

    if (l == 1U && m == 1U) {
        mode_ = Mode::Identity;
        l_ = 1U;
        m_ = 1U;
        tapsPerPhase_ = 0U;
        tablePhases_ = 0U;
        groupDelayFrames_ = 0.0;
    } else if (l <= MAX_EXACT_PHASES) {
        mode_ = Mode::ExactPolyphase;
        buildExactFilter(l, m);
    } else {
        mode_ = Mode::InterpolatedPolyphase;
        buildInterpolatedFilter(inputRateHz);
    }

    const size_t histFrames = (tapsPerPhase_ > 0U) ? (tapsPerPhase_ - 1U) : 0U;
    history_.assign(histFrames * PCM_OUTPUT_CHANNELS, 0.0f);
    work_.assign((histFrames + SLICE_FRAMES) * PCM_OUTPUT_CHANNELS, 0.0f);
    configured_ = true;
    reset();
    return true;
}

void PcmToStereo48k::buildExactFilter(uint32_t l, uint32_t m) {
    l_ = l;
    m_ = m;
    // Scale taps per phase by ceil(M / L) when decimating so the prototype filter
    // keeps the same sharp transition band relative to the narrower Nyquist.
    const size_t decimationScale = (m > l) ? ((static_cast<size_t>(m) + l - 1U) / l) : 1U;
    tapsPerPhase_ = BASE_TAPS_PER_PHASE * decimationScale;
    tablePhases_ = l;
    const double cutoff = CUTOFF_FRACTION * 0.5 / static_cast<double>(std::max(l, m));
    buildPrototypePhases(l, l, tapsPerPhase_, cutoff, taps_);
    const double protoCenter = static_cast<double>(tapsPerPhase_ * l - 1U) * 0.5;
    groupDelayFrames_ = protoCenter / static_cast<double>(m);
}

void PcmToStereo48k::buildInterpolatedFilter(uint32_t inputRateHz) {
    l_ = 1U;
    m_ = 1U;
    fracStep_ = static_cast<double>(inputRateHz) / static_cast<double>(PCM_OUTPUT_RATE_HZ);
    const size_t decimationScale =
        (inputRateHz > PCM_OUTPUT_RATE_HZ) ? static_cast<size_t>(std::ceil(fracStep_)) : 1U;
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

void PcmToStereo48k::reset() noexcept {
    std::fill(history_.begin(), history_.end(), 0.0f);
    std::fill(block_.begin(), block_.end(), 0.0f);
    pendingFrames_ = 0U;
    const size_t histFrames = (tapsPerPhase_ > 0U) ? (tapsPerPhase_ - 1U) : 0U;
    exactPos_ = static_cast<int64_t>(histFrames) * static_cast<int64_t>(l_);
    fracPos_ = static_cast<double>(histFrames);
}

void PcmToStereo48k::pushOutputFrame(float left, float right, EmitFn emit, void* ctx,
                                     size_t& emitted) {
    const size_t outIdx = pendingFrames_ * PCM_OUTPUT_CHANNELS;
    block_[outIdx] = clampSample(left);
    block_[outIdx + 1U] = clampSample(right);
    ++pendingFrames_;
    if (pendingFrames_ == PCM_BLOCK_FRAMES) {
        emit(ctx, StereoBlock{block_});
        pendingFrames_ = 0U;
        ++emitted;
    }
}

size_t PcmToStereo48k::processRaw(std::span<const float> interleaved, EmitFn emit, void* ctx) {
    if (!configured_ || emit == nullptr) return 0U;
    const size_t inCh = channelCount(options_.layout);
    const size_t totalInFrames = interleaved.size() / inCh;
    if (totalInFrames == 0U) return 0U;

    size_t emitted = 0U;
    if (mode_ == Mode::Identity) {
        for (size_t f = 0U; f < totalInFrames; ++f) {
            float left = 0.0f;
            float right = 0.0f;
            downmixFrame(interleaved.subspan(f * inCh, inCh), options_, left, right);
            pushOutputFrame(left, right, emit, ctx, emitted);
        }
        return emitted;
    }

    const size_t histFrames = tapsPerPhase_ - 1U;
    size_t frameOffset = 0U;
    while (frameOffset < totalInFrames) {
        const size_t slice = std::min(SLICE_FRAMES, totalInFrames - frameOffset);
        if (histFrames > 0U) {
            std::copy_n(history_.data(), histFrames * PCM_OUTPUT_CHANNELS, work_.data());
        }
        for (size_t f = 0U; f < slice; ++f) {
            float left = 0.0f;
            float right = 0.0f;
            downmixFrame(interleaved.subspan((frameOffset + f) * inCh, inCh), options_, left,
                         right);
            const size_t dst = (histFrames + f) * PCM_OUTPUT_CHANNELS;
            work_[dst] = left;
            work_[dst + 1U] = right;
        }

        const int64_t avail = static_cast<int64_t>(histFrames) + static_cast<int64_t>(slice);
        if (mode_ == Mode::ExactPolyphase) {
            const auto l64 = static_cast<int64_t>(l_);
            const auto m64 = static_cast<int64_t>(m_);
            while (exactPos_ / l64 < avail) {
                const auto phase = static_cast<size_t>(exactPos_ % l64);
                const auto newest = static_cast<size_t>(exactPos_ / l64);
                const float* const branch = taps_.data() + phase * tapsPerPhase_;
                float accL = 0.0f;
                float accR = 0.0f;
                for (size_t t = 0U; t < tapsPerPhase_; ++t) {
                    const size_t idx = (newest - t) * PCM_OUTPUT_CHANNELS;
                    const float coeff = branch[t];
                    accL += coeff * work_[idx];
                    accR += coeff * work_[idx + 1U];
                }
                pushOutputFrame(accL, accR, emit, ctx, emitted);
                exactPos_ += m64;
            }
            exactPos_ -= static_cast<int64_t>(slice) * l64;
        } else {
            while (static_cast<int64_t>(fracPos_) < avail) {
                const auto newest = static_cast<size_t>(fracPos_);
                const double alpha = fracPos_ - static_cast<double>(newest);
                const double scaled = alpha * static_cast<double>(tablePhases_);
                const size_t p0 = std::min(static_cast<size_t>(scaled), tablePhases_ - 1U);
                const auto w1 = static_cast<float>(scaled - static_cast<double>(p0));
                const float w0 = 1.0f - w1;
                const float* const b0 = taps_.data() + p0 * tapsPerPhase_;
                const float* const b1 = taps_.data() + (p0 + 1U) * tapsPerPhase_;
                float accL = 0.0f;
                float accR = 0.0f;
                for (size_t t = 0U; t < tapsPerPhase_; ++t) {
                    const size_t idx = (newest - t) * PCM_OUTPUT_CHANNELS;
                    const float coeff = w0 * b0[t] + w1 * b1[t];
                    accL += coeff * work_[idx];
                    accR += coeff * work_[idx + 1U];
                }
                pushOutputFrame(accL, accR, emit, ctx, emitted);
                fracPos_ += fracStep_;
            }
            fracPos_ -= static_cast<double>(slice);
        }

        if (histFrames > 0U) {
            std::copy_n(work_.data() + slice * PCM_OUTPUT_CHANNELS,
                        histFrames * PCM_OUTPUT_CHANNELS, history_.data());
        }
        frameOffset += slice;
    }
    return emitted;
}

size_t PcmToStereo48k::flushWithSilenceRaw(EmitFn emit, void* ctx) {
    if (!configured_ || emit == nullptr || pendingFrames_ == 0U) return 0U;
    std::fill(block_.begin() + static_cast<ptrdiff_t>(pendingFrames_ * PCM_OUTPUT_CHANNELS),
              block_.end(), 0.0f);
    emit(ctx, StereoBlock{block_});
    pendingFrames_ = 0U;
    return 1U;
}

} // namespace satellite::audio
