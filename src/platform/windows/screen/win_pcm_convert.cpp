// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/windows/screen/win_pcm_convert.h"

#include "core/bits.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace satellite::screen {

namespace {

constexpr float TOP_SIDE_GAIN = 0.5F;
constexpr float TOP_CENTER_GAIN = 0.35355339F; // 1 / (2 * sqrt(2))
constexpr float I16_SCALE = 1.0F / 32768.0F;
constexpr float I32_SCALE = 1.0F / 2147483648.0F;

struct SpeakerWeight {
    uint32_t bit;
    float left;
    float right;
};

constexpr std::array<SpeakerWeight, 18> SPEAKER_WEIGHTS{{
    {WIN_SPEAKER_FRONT_LEFT, 1.0F, 0.0F},
    {WIN_SPEAKER_FRONT_RIGHT, 0.0F, 1.0F},
    {WIN_SPEAKER_FRONT_CENTER, ITU_BS775_CENTER_GAIN, ITU_BS775_CENTER_GAIN},
    {WIN_SPEAKER_LOW_FREQUENCY, 0.0F, 0.0F},
    {WIN_SPEAKER_BACK_LEFT, ITU_BS775_SURROUND_GAIN, 0.0F},
    {WIN_SPEAKER_BACK_RIGHT, 0.0F, ITU_BS775_SURROUND_GAIN},
    {WIN_SPEAKER_FRONT_LEFT_OF_CENTER, ITU_BS775_SURROUND_GAIN, 0.0F},
    {WIN_SPEAKER_FRONT_RIGHT_OF_CENTER, 0.0F, ITU_BS775_SURROUND_GAIN},
    {WIN_SPEAKER_BACK_CENTER, ITU_BS775_BACK_CENTER_GAIN, ITU_BS775_BACK_CENTER_GAIN},
    {WIN_SPEAKER_SIDE_LEFT, ITU_BS775_SURROUND_GAIN, 0.0F},
    {WIN_SPEAKER_SIDE_RIGHT, 0.0F, ITU_BS775_SURROUND_GAIN},
    {WIN_SPEAKER_TOP_CENTER, TOP_CENTER_GAIN, TOP_CENTER_GAIN},
    {WIN_SPEAKER_TOP_FRONT_LEFT, TOP_SIDE_GAIN, 0.0F},
    {WIN_SPEAKER_TOP_FRONT_CENTER, TOP_CENTER_GAIN, TOP_CENTER_GAIN},
    {WIN_SPEAKER_TOP_FRONT_RIGHT, 0.0F, TOP_SIDE_GAIN},
    {WIN_SPEAKER_TOP_BACK_LEFT, TOP_SIDE_GAIN, 0.0F},
    {WIN_SPEAKER_TOP_BACK_CENTER, TOP_CENTER_GAIN, TOP_CENTER_GAIN},
    {WIN_SPEAKER_TOP_BACK_RIGHT, 0.0F, TOP_SIDE_GAIN},
}};

uint32_t defaultSpeakerMask(uint16_t channels) noexcept {
    switch (channels) {
    case 1:
        return WIN_SPEAKER_FRONT_CENTER;
    case 2:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT;
    case 3:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT | WIN_SPEAKER_FRONT_CENTER;
    case 4:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT | WIN_SPEAKER_BACK_LEFT |
               WIN_SPEAKER_BACK_RIGHT;
    case 5:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT | WIN_SPEAKER_FRONT_CENTER |
               WIN_SPEAKER_BACK_LEFT | WIN_SPEAKER_BACK_RIGHT;
    case 6:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT | WIN_SPEAKER_FRONT_CENTER |
               WIN_SPEAKER_LOW_FREQUENCY | WIN_SPEAKER_BACK_LEFT | WIN_SPEAKER_BACK_RIGHT;
    case 7:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT | WIN_SPEAKER_FRONT_CENTER |
               WIN_SPEAKER_LOW_FREQUENCY | WIN_SPEAKER_BACK_CENTER | WIN_SPEAKER_SIDE_LEFT |
               WIN_SPEAKER_SIDE_RIGHT;
    case 8:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT | WIN_SPEAKER_FRONT_CENTER |
               WIN_SPEAKER_LOW_FREQUENCY | WIN_SPEAKER_BACK_LEFT | WIN_SPEAKER_BACK_RIGHT |
               WIN_SPEAKER_SIDE_LEFT | WIN_SPEAKER_SIDE_RIGHT;
    default:
        return WIN_SPEAKER_FRONT_LEFT | WIN_SPEAKER_FRONT_RIGHT;
    }
}

const char* encodingLabel(WinSampleEncoding encoding) noexcept {
    switch (encoding) {
    case WinSampleEncoding::Float32:
        return "float32";
    case WinSampleEncoding::Int16:
        return "pcm16";
    case WinSampleEncoding::Int24Packed:
    case WinSampleEncoding::Int24In32:
        return "pcm24";
    case WinSampleEncoding::Int32:
        return "pcm32";
    }
    return "unknown";
}

float decodeSample(const uint8_t* ptr, WinSampleEncoding encoding) noexcept {
    switch (encoding) {
    case WinSampleEncoding::Float32: {
        float value = 0.0F;
        std::memcpy(&value, ptr, sizeof(value));
        return std::isfinite(value) ? value : 0.0F;
    }
    case WinSampleEncoding::Int16: {
        const int16_t raw = bits::asInt16(bits::loadLe16(ptr));
        return static_cast<float>(raw) * I16_SCALE;
    }
    case WinSampleEncoding::Int24Packed: {
        const uint32_t packed =
            (bits::u32(ptr[0]) << 8U) | (bits::u32(ptr[1]) << 16U) | (bits::u32(ptr[2]) << 24U);
        return static_cast<float>(bits::asInt32(packed)) * I32_SCALE;
    }
    case WinSampleEncoding::Int24In32: {
        const uint32_t masked = bits::loadLe32(ptr) & 0xFFFFFF00U;
        return static_cast<float>(bits::asInt32(masked)) * I32_SCALE;
    }
    case WinSampleEncoding::Int32: {
        const int32_t raw = bits::asInt32(bits::loadLe32(ptr));
        return static_cast<float>(raw) * I32_SCALE;
    }
    }
    return 0.0F;
}

float clampUnit(float v) noexcept {
    if (v > 1.0F) return 1.0F;
    if (v < -1.0F) return -1.0F;
    return v;
}

bool spanAllZero(const float* samples, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        if (samples[i] != 0.0F) return false;
    }
    return true;
}

std::chrono::microseconds framesToMicros(size_t frames, uint32_t rateHz) noexcept {
    const uint64_t us =
        (static_cast<uint64_t>(frames) * 1'000'000ULL) / static_cast<uint64_t>(rateHz);
    return std::chrono::microseconds(static_cast<int64_t>(us));
}

} // namespace

bool isValidWinPcmFormat(const WinPcmFormat& format) noexcept {
    const bool validRate =
        format.sampleRateHz >= WIN_PCM_MIN_RATE_HZ && format.sampleRateHz <= WIN_PCM_MAX_RATE_HZ;
    const bool validChannels = format.channels >= 1 && format.channels <= WIN_PCM_MAX_CHANNELS;
    return validRate && validChannels;
}

size_t bytesPerSample(WinSampleEncoding encoding) noexcept {
    switch (encoding) {
    case WinSampleEncoding::Float32:
        return 4;
    case WinSampleEncoding::Int16:
        return 2;
    case WinSampleEncoding::Int24Packed:
        return 3;
    case WinSampleEncoding::Int24In32:
    case WinSampleEncoding::Int32:
        return 4;
    }
    return 0;
}

std::string describeWinPcmFormat(const WinPcmFormat& format) {
    return std::to_string(format.sampleRateHz) + " Hz, " + std::to_string(format.channels) +
           " ch, " + encodingLabel(format.encoding);
}

WinDownmixMatrix buildWinDownmixMatrix(uint16_t channels, uint32_t channelMask) noexcept {
    WinDownmixMatrix matrix;
    if (channels == 0 || channels > WIN_PCM_MAX_CHANNELS) return matrix;
    matrix.channels = channels;

    if (channels == 1) {
        matrix.left[0] = 1.0F;
        matrix.right[0] = 1.0F;
        return matrix;
    }

    const uint32_t mask = channelMask != 0U ? channelMask : defaultSpeakerMask(channels);
    size_t slot = 0;
    for (const SpeakerWeight& sw : SPEAKER_WEIGHTS) {
        if ((mask & sw.bit) == 0U) continue;
        if (slot >= channels) break;
        matrix.left[slot] = sw.left;
        matrix.right[slot] = sw.right;
        ++slot;
    }

    // If a custom mask had fewer recognised bits than channels, fall back to direct
    // stereo for the first two slots when nothing was assigned at all.
    if (slot == 0) {
        matrix.left[0] = 1.0F;
        matrix.right[1] = 1.0F;
    }
    return matrix;
}

void downmixWinPcmToStereo(const uint8_t* data, size_t frames, const WinPcmFormat& format,
                           const WinDownmixMatrix& matrix, bool silent, float* outStereo) noexcept {
    if (frames == 0 || outStereo == nullptr) return;
    if (silent || data == nullptr || format.channels == 0) {
        std::fill_n(outStereo, frames * PC_SOUND_CHANNELS, 0.0F);
        return;
    }

    const size_t sampleBytes = bytesPerSample(format.encoding);
    const size_t chCount = format.channels;
    const size_t frameStride = sampleBytes * chCount;

    if (format.encoding == WinSampleEncoding::Float32 && chCount == 2 && matrix.left[0] == 1.0F &&
        matrix.right[0] == 0.0F && matrix.left[1] == 0.0F && matrix.right[1] == 1.0F) {
        for (size_t f = 0; f < frames; ++f) {
            const uint8_t* framePtr = data + f * frameStride;
            outStereo[f * 2] = clampUnit(decodeSample(framePtr, WinSampleEncoding::Float32));
            outStereo[f * 2 + 1] =
                clampUnit(decodeSample(framePtr + sampleBytes, WinSampleEncoding::Float32));
        }
        return;
    }

    for (size_t f = 0; f < frames; ++f) {
        const uint8_t* framePtr = data + f * frameStride;
        float sumL = 0.0F;
        float sumR = 0.0F;
        for (size_t c = 0; c < chCount; ++c) {
            const float gainL = matrix.left[c];
            const float gainR = matrix.right[c];
            if (gainL == 0.0F && gainR == 0.0F) continue;
            const float sample = decodeSample(framePtr + c * sampleBytes, format.encoding);
            sumL += sample * gainL;
            sumR += sample * gainR;
        }
        outStereo[f * 2] = clampUnit(sumL);
        outStereo[f * 2 + 1] = clampUnit(sumR);
    }
}

uint8_t capturedVorbisChannels(const WinPcmFormat& format) noexcept {
    if (format.channels == 8U) return 8U;
    if (format.channels == 6U) return 6U;
    return 2U;
}

void reorderWinPcmToVorbis(const uint8_t* data, size_t frames, const WinPcmFormat& format,
                           bool silent, float* outVorbis) noexcept {
    const uint8_t outCh = capturedVorbisChannels(format);
    if (frames == 0U || outVorbis == nullptr) return;
    if (silent || data == nullptr || format.channels < outCh) {
        std::fill_n(outVorbis, frames * outCh, 0.0F);
        return;
    }
    const size_t sampleBytes = bytesPerSample(format.encoding);
    const size_t frameStride = sampleBytes * format.channels;

    // Build source channel index map from WAVEFORMATEXTENSIBLE channelMask (or default order).
    const uint32_t mask =
        format.channelMask != 0U ? format.channelMask : defaultSpeakerMask(format.channels);
    int idxFl = 0, idxFr = 1, idxFc = 2, idxLfe = 3, idxBl = 4, idxBr = 5, idxSl = 6, idxSr = 7;
    if (format.channelMask != 0U) {
        idxFl = idxFr = idxFc = idxLfe = idxBl = idxBr = idxSl = idxSr = -1;
        int slot = 0;
        for (const SpeakerWeight& sw : SPEAKER_WEIGHTS) {
            if ((mask & sw.bit) == 0U) continue;
            if (slot >= static_cast<int>(format.channels)) break;
            if (sw.bit == WIN_SPEAKER_FRONT_LEFT) {
                idxFl = slot;
            } else if (sw.bit == WIN_SPEAKER_FRONT_RIGHT) {
                idxFr = slot;
            } else if (sw.bit == WIN_SPEAKER_FRONT_CENTER) {
                idxFc = slot;
            } else if (sw.bit == WIN_SPEAKER_LOW_FREQUENCY) {
                idxLfe = slot;
            } else if (sw.bit == WIN_SPEAKER_BACK_LEFT) {
                idxBl = slot;
            } else if (sw.bit == WIN_SPEAKER_BACK_RIGHT) {
                idxBr = slot;
            } else if (sw.bit == WIN_SPEAKER_SIDE_LEFT) {
                idxSl = slot;
            } else if (sw.bit == WIN_SPEAKER_SIDE_RIGHT) {
                idxSr = slot;
            }
            ++slot;
        }
        // 5.1 side-speaker layout (KSAUDIO_SPEAKER_5POINT1_SURROUND) uses SL/SR instead of BL/BR.
        if (outCh == 6U && idxBl < 0 && idxSl >= 0) idxBl = idxSl;
        if (outCh == 6U && idxBr < 0 && idxSr >= 0) idxBr = idxSr;
    }

    const auto readAt = [&](const uint8_t* framePtr, int idx) noexcept -> float {
        if (idx < 0 || idx >= static_cast<int>(format.channels)) return 0.0F;
        return clampUnit(
            decodeSample(framePtr + static_cast<size_t>(idx) * sampleBytes, format.encoding));
    };

    if (outCh == 6U) {
        // RFC 7845 5.1 Vorbis order: [FL, FC, FR, RL, RR, LFE]
        for (size_t f = 0U; f < frames; ++f) {
            const uint8_t* fp = data + f * frameStride;
            float* dst = outVorbis + f * 6U;
            dst[0] = readAt(fp, idxFl);
            dst[1] = readAt(fp, idxFc);
            dst[2] = readAt(fp, idxFr);
            dst[3] = readAt(fp, idxBl);
            dst[4] = readAt(fp, idxBr);
            dst[5] = readAt(fp, idxLfe);
        }
        return;
    }

    if (outCh == 8U) {
        // RFC 7845 7.1 Vorbis order: [FL, FC, FR, SL, SR, RL, RR, LFE]
        for (size_t f = 0U; f < frames; ++f) {
            const uint8_t* fp = data + f * frameStride;
            float* dst = outVorbis + f * 8U;
            dst[0] = readAt(fp, idxFl);
            dst[1] = readAt(fp, idxFc);
            dst[2] = readAt(fp, idxFr);
            dst[3] = readAt(fp, idxSl);
            dst[4] = readAt(fp, idxSr);
            dst[5] = readAt(fp, idxBl);
            dst[6] = readAt(fp, idxBr);
            dst[7] = readAt(fp, idxLfe);
        }
        return;
    }

    const WinDownmixMatrix mat = buildWinDownmixMatrix(format.channels, format.channelMask);
    downmixWinPcmToStereo(data, frames, format, mat, silent, outVorbis);
}

bool WinPcmPipeline::configure(const WinPcmFormat& format, bool preserveMultichannel) {
    configured_ = false;
    if (!isValidWinPcmFormat(format)) return false;

    format_ = format;
    outputChannels_ = (preserveMultichannel && (format.channels == 6U || format.channels == 8U))
                          ? static_cast<uint8_t>(format.channels)
                          : static_cast<uint8_t>(PC_SOUND_CHANNELS);
    matrix_ = buildWinDownmixMatrix(format.channels, format.channelMask);

    if (!resampler_.configure(format.sampleRateHz, AUDIO_SAMPLE_RATE, outputChannels_,
                              SLICE_INPUT_FRAMES)) {
        return false;
    }

    // Pre-size every scratch buffer for outputChannels_ so push() never allocates.
    const size_t ch = outputChannels_;
    stereoScratch_.assign(SLICE_INPUT_FRAMES * ch, 0.0F);
    if (resampler_.identity()) {
        resampledScratch_.clear();
    } else {
        resampledScratch_.assign(resampler_.maxOutputFrames(SLICE_INPUT_FRAMES) * ch, 0.0F);
    }

    configured_ = true;
    reset();
    return true;
}

void WinPcmPipeline::reset() noexcept {
    resampler_.reset();
    std::fill(block_.begin(), block_.end(), 0.0F);
    blockFrames_ = 0;
    blockStartValid_ = false;
    pendingNonSilent_ = false;
}

void WinPcmPipeline::emitFrames(const float* pcm, size_t frames,
                                std::chrono::steady_clock::time_point firstFrameTime,
                                ISoundSink& sink) noexcept {
    const size_t ch = outputChannels_;
    const size_t blockSamples = PC_SOUND_BLOCK_FRAMES * ch;
    size_t consumed = 0;
    while (consumed < frames) {
        if (blockFrames_ == 0) {
            blockStart_ = firstFrameTime + framesToMicros(consumed, AUDIO_SAMPLE_RATE);
            blockStartValid_ = true;
        }
        const size_t space = PC_SOUND_BLOCK_FRAMES - blockFrames_;
        const size_t take = std::min(space, frames - consumed);
        std::memcpy(block_.data() + blockFrames_ * ch, pcm + consumed * ch,
                    take * ch * sizeof(float));
        blockFrames_ += take;
        consumed += take;

        if (blockFrames_ == PC_SOUND_BLOCK_FRAMES) {
            const bool blockSilent = spanAllZero(block_.data(), blockSamples);
            if (!blockSilent) pendingNonSilent_ = true;
            if (outputChannels_ == PC_SOUND_CHANNELS) {
                sink.onSound(PcSoundBlock(block_.data(), PC_SOUND_BLOCK_SAMPLES), blockStart_);
            } else {
                PcAudioBlock blk;
                blk.interleaved = block_.data();
                blk.frames = static_cast<uint16_t>(PC_SOUND_BLOCK_FRAMES);
                blk.channels = outputChannels_;
                sink.onAudio(blk, blockStart_);
            }
            blockFrames_ = 0;
            blockStartValid_ = false;
        }
    }
    if (blockFrames_ > 0 && !spanAllZero(block_.data(), blockFrames_ * ch)) {
        pendingNonSilent_ = true;
    }
}

void WinPcmPipeline::push(const uint8_t* data, size_t inputFrames, bool silent,
                          std::chrono::steady_clock::time_point packetStart,
                          ISoundSink& sink) noexcept {
    if (!configured_ || inputFrames == 0) return;

    const size_t ch = outputChannels_;
    const size_t frameStride = bytesPerSample(format_.encoding) * format_.channels;
    const auto delayUs =
        std::chrono::microseconds(static_cast<int64_t>(std::llround(resampler_.groupDelayUs())));
    const size_t resampledCapFrames = resampledScratch_.size() / ch;

    size_t offset = 0;
    while (offset < inputFrames) {
        const size_t slice = std::min(SLICE_INPUT_FRAMES, inputFrames - offset);
        const uint8_t* slicePtr =
            (silent || data == nullptr) ? nullptr : data + offset * frameStride;
        if (outputChannels_ > PC_SOUND_CHANNELS) {
            reorderWinPcmToVorbis(slicePtr, slice, format_, silent, stereoScratch_.data());
        } else {
            downmixWinPcmToStereo(slicePtr, slice, format_, matrix_, silent, stereoScratch_.data());
        }
        const bool sliceZero = silent || spanAllZero(stereoScratch_.data(), slice * ch);
        if (!sliceZero) pendingNonSilent_ = true;

        const auto sliceTime = packetStart + framesToMicros(offset, format_.sampleRateHz) - delayUs;
        if (resampler_.identity()) {
            emitFrames(stereoScratch_.data(), slice, sliceTime, sink);
        } else {
            const size_t outFrames =
                resampler_.process(stereoScratch_.data(), slice, resampledScratch_.data(),
                                   resampledCapFrames, sliceZero, true);
            emitFrames(resampledScratch_.data(), outFrames, sliceTime, sink);
        }
        offset += slice;
    }

    if (silent && resampler_.historyAllZero() && blockFrames_ == 0) pendingNonSilent_ = false;
}

void WinPcmPipeline::flushSilenceTail(size_t tailBlocks, std::chrono::steady_clock::time_point now,
                                      ISoundSink& sink) noexcept {
    if (!configured_) return;
    const size_t ch = outputChannels_;
    auto ts = blockStartValid_ ? blockStart_ : now;
    const auto emitBlock = [&](const float* ptr, std::chrono::steady_clock::time_point t) noexcept {
        if (outputChannels_ == PC_SOUND_CHANNELS) {
            sink.onSound(PcSoundBlock(ptr, PC_SOUND_BLOCK_SAMPLES), t);
        } else {
            PcAudioBlock blk;
            blk.interleaved = ptr;
            blk.frames = static_cast<uint16_t>(PC_SOUND_BLOCK_FRAMES);
            blk.channels = outputChannels_;
            sink.onAudio(blk, t);
        }
    };
    if (blockFrames_ > 0) {
        std::fill(block_.begin() + static_cast<ptrdiff_t>(blockFrames_ * ch),
                  block_.begin() + static_cast<ptrdiff_t>(PC_SOUND_BLOCK_FRAMES * ch), 0.0F);
        emitBlock(block_.data(), ts);
        ts += std::chrono::microseconds(AUDIO_FRAME_US);
    }
    std::array<float, PC_SOUND_BLOCK_FRAMES * PC_SOUND_MAX_CHANNELS> zeroBlock{};
    for (size_t i = 0; i < tailBlocks; ++i) {
        emitBlock(zeroBlock.data(), ts);
        ts += std::chrono::microseconds(AUDIO_FRAME_US);
    }
    reset();
}

} // namespace satellite::screen
