// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure PCM conversion for Windows WASAPI loopback sound: decodes shared-mode mix
// formats (float32, PCM16, PCM24 packed/in-32, PCM32), downmixes mono and surround
// (5.1/7.1 via ITU-R BS.775) to stereo float32, resamples to 48 kHz with a
// polyphase windowed-sinc FIR filter, and emits fixed 240-frame (5 ms)
// PcSoundBlock chunks. Free of Win32 headers so every CI platform tests it.
#pragma once

#include "core/screen/sound_port.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace satellite::screen {

// Windows WAVEFORMATEXTENSIBLE dwChannelMask speaker position bits (mmreg.h).
inline constexpr uint32_t WIN_SPEAKER_FRONT_LEFT = 0x00000001U;
inline constexpr uint32_t WIN_SPEAKER_FRONT_RIGHT = 0x00000002U;
inline constexpr uint32_t WIN_SPEAKER_FRONT_CENTER = 0x00000004U;
inline constexpr uint32_t WIN_SPEAKER_LOW_FREQUENCY = 0x00000008U;
inline constexpr uint32_t WIN_SPEAKER_BACK_LEFT = 0x00000010U;
inline constexpr uint32_t WIN_SPEAKER_BACK_RIGHT = 0x00000020U;
inline constexpr uint32_t WIN_SPEAKER_FRONT_LEFT_OF_CENTER = 0x00000040U;
inline constexpr uint32_t WIN_SPEAKER_FRONT_RIGHT_OF_CENTER = 0x00000080U;
inline constexpr uint32_t WIN_SPEAKER_BACK_CENTER = 0x00000100U;
inline constexpr uint32_t WIN_SPEAKER_SIDE_LEFT = 0x00000200U;
inline constexpr uint32_t WIN_SPEAKER_SIDE_RIGHT = 0x00000400U;
inline constexpr uint32_t WIN_SPEAKER_TOP_CENTER = 0x00000800U;
inline constexpr uint32_t WIN_SPEAKER_TOP_FRONT_LEFT = 0x00001000U;
inline constexpr uint32_t WIN_SPEAKER_TOP_FRONT_CENTER = 0x00002000U;
inline constexpr uint32_t WIN_SPEAKER_TOP_FRONT_RIGHT = 0x00004000U;
inline constexpr uint32_t WIN_SPEAKER_TOP_BACK_LEFT = 0x00008000U;
inline constexpr uint32_t WIN_SPEAKER_TOP_BACK_CENTER = 0x00010000U;
inline constexpr uint32_t WIN_SPEAKER_TOP_BACK_RIGHT = 0x00020000U;

inline constexpr size_t WIN_PCM_MAX_CHANNELS = 16;
inline constexpr uint32_t WIN_PCM_MIN_RATE_HZ = 8000;
inline constexpr uint32_t WIN_PCM_MAX_RATE_HZ = 384000;

// ITU-R BS.775-3 stereo downmix factor (-3 dB = 1 / sqrt(2)).
inline constexpr float ITU_BS775_SURROUND_GAIN = 0.7071067811865475F;
inline constexpr float ITU_BS775_CENTER_GAIN = 0.7071067811865475F;
inline constexpr float ITU_BS775_BACK_CENTER_GAIN = 0.5F;

enum class WinSampleEncoding : uint8_t {
    Float32,
    Int16,
    Int24Packed,
    Int24In32,
    Int32,
};

struct WinPcmFormat {
    uint32_t sampleRateHz = AUDIO_SAMPLE_RATE;
    uint16_t channels = static_cast<uint16_t>(PC_SOUND_CHANNELS);
    uint32_t channelMask = 0;
    WinSampleEncoding encoding = WinSampleEncoding::Float32;
    uint16_t validBitsPerSample = 32;

    bool operator==(const WinPcmFormat&) const = default;
};

struct WinDownmixMatrix {
    uint16_t channels = 0;
    std::array<float, WIN_PCM_MAX_CHANNELS> left{};
    std::array<float, WIN_PCM_MAX_CHANNELS> right{};
};

bool isValidWinPcmFormat(const WinPcmFormat& format) noexcept;
size_t bytesPerSample(WinSampleEncoding encoding) noexcept;
std::string describeWinPcmFormat(const WinPcmFormat& format);

// Builds stereo (L, R) channel gains for `channels` interleaved input channels
// ordered according to `channelMask` (WAVEFORMATEXTENSIBLE LSB-to-MSB order),
// or Windows default speaker order when `channelMask == 0`.
WinDownmixMatrix buildWinDownmixMatrix(uint16_t channels, uint32_t channelMask) noexcept;

// Decodes and downmixes `frames` interleaved input frames into `outStereo`
// (which must hold at least `frames * 2` floats). When `silent` is true, `data`
// is never dereferenced and `outStereo` is filled with exact 0.0F.
void downmixWinPcmToStereo(const uint8_t* data, size_t frames, const WinPcmFormat& format,
                           const WinDownmixMatrix& matrix, bool silent, float* outStereo) noexcept;

// Reorders Windows WAVEFORMATEXTENSIBLE 5.1/7.1 PCM into RFC 7845 Vorbis channel order:
//   5.1: Windows [FL,FR,FC,LFE,BL/SL,BR/SR] -> Vorbis [FL,FC,FR,RL,RR,LFE]
//   7.1: Windows [FL,FR,FC,LFE,BL,BR,SL,SR] -> Vorbis [FL,FC,FR,SL,SR,RL,RR,LFE]
// Returns the output channel count (2, 6, or 8). Allocates nothing.
uint8_t capturedVorbisChannels(const WinPcmFormat& format) noexcept;
void reorderWinPcmToVorbis(const uint8_t* data, size_t frames, const WinPcmFormat& format,
                           bool silent, float* outVorbis) noexcept;

// Allocation-free hot-path pipeline: downmix or RFC 7845 multichannel reorder ->
// polyphase resample to 48 kHz -> 240-frame (5 ms) PcSoundBlock / PcAudioBlock
// chunker. All buffers are sized in configure().
class WinPcmPipeline {
  public:
    WinPcmPipeline() = default;

    // Configures for `format` -> 48 kHz stereo (or 5.1/7.1 RFC 7845 Vorbis when
    // `preserveMultichannel` is true and `format.channels` is 6 or 8) and
    // pre-allocates scratch memory. Returns false when `format` is invalid.
    bool configure(const WinPcmFormat& format, bool preserveMultichannel = false);
    void reset() noexcept;

    bool configured() const noexcept { return configured_; }
    bool isIdentityRate() const noexcept { return upsample_ == 1 && downsample_ == 1; }
    uint8_t outputChannels() const noexcept { return outputChannels_; }
    const WinPcmFormat& format() const noexcept { return format_; }
    bool hasPendingAudio() const noexcept { return pendingNonSilent_; }

    // Processes `inputFrames` from `data` (ignored when `silent` is true) and
    // delivers every completed 240-frame block to `sink.onSound` (2ch) or
    // `sink.onAudio` (5.1 / 7.1 RFC 7845). Allocates nothing and takes no lock.
    void push(const uint8_t* data, size_t inputFrames, bool silent,
              std::chrono::steady_clock::time_point packetStart, ISoundSink& sink) noexcept;

    // Emits exact-zero tail blocks to drain any buffered non-silent audio once
    // capture stops delivering events during silence, then resets buffers.
    void flushSilenceTail(size_t tailBlocks, std::chrono::steady_clock::time_point now,
                          ISoundSink& sink) noexcept;

  private:
    static constexpr size_t SLICE_INPUT_FRAMES = 960;

    void buildFilter();
    size_t resampleSlice(const float* inPcm, size_t inFrames, bool inputAllZero) noexcept;
    void emitFrames(const float* pcm, size_t frames,
                    std::chrono::steady_clock::time_point firstFrameTime,
                    ISoundSink& sink) noexcept;

    bool configured_ = false;
    uint8_t outputChannels_ = static_cast<uint8_t>(PC_SOUND_CHANNELS);
    WinPcmFormat format_{};
    WinDownmixMatrix matrix_{};

    // Polyphase rational resampler state (outRate / inRate = upsample_ / downsample_).
    uint32_t upsample_ = 1;
    uint32_t downsample_ = 1;
    size_t tapsPerPhase_ = 0;
    bool linearFallback_ = false;
    int64_t phasePos_ = 0;
    double linearPos_ = 0.0;
    double linearStep_ = 1.0;
    double groupDelayUs_ = 0.0;
    bool historyAllZero_ = true;

    std::vector<float> taps_;
    std::vector<float> history_;
    std::vector<float> work_;
    std::vector<float> stereoScratch_;
    std::vector<float> resampledScratch_;

    // 240-frame (5 ms) output block accumulator (up to 8ch RFC 7845).
    std::array<float, PC_SOUND_BLOCK_FRAMES * PC_SOUND_MAX_CHANNELS> block_{};
    size_t blockFrames_ = 0;
    std::chrono::steady_clock::time_point blockStart_{};
    bool blockStartValid_ = false;
    bool pendingNonSilent_ = false;
};

} // namespace satellite::screen
