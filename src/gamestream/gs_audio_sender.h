// SPDX-License-Identifier: LGPL-3.0-or-later

// Zero-lock, zero-steady-state-allocation Audio UDP (48000) sender:
//   - 5 ms 48 kHz Opus (2.0 stereo, 5.1 & 7.1 surround RFC 7845 Mapping Family 1)
//   - RS(6,4) GF(2^8) Cauchy parity (4 data + 2 parity) via Satellite's SIMD kernel
//   - Optional AES-128-CBC encryption using pre-allocated EVP_CIPHER_CTX
#pragma once

#include "adapters/screen/gf_kernel.h"
#include "gamestream/gs_types.h"
#include "gamestream/gs_video_sender.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace satellite::gamestream {

inline constexpr uint32_t AUDIO_SAMPLE_RATE_HZ = 48000U;
inline constexpr size_t AUDIO_FRAME_SAMPLES_5MS = 240U;
inline constexpr size_t AUDIO_RTP_HEADER_BYTES = 12U;
inline constexpr size_t AUDIO_FEC_HEADER_BYTES = 12U;
inline constexpr size_t AUDIO_FEC_DATA_SHARDS = 4U;
inline constexpr size_t AUDIO_FEC_PARITY_SHARDS = 2U;
inline constexpr size_t AUDIO_FEC_TOTAL_SHARDS = AUDIO_FEC_DATA_SHARDS + AUDIO_FEC_PARITY_SHARDS;
inline constexpr size_t AUDIO_MAX_WIRE_PAYLOAD = 512U;
inline constexpr uint8_t AUDIO_RTP_PT_OPUS = 97U;
inline constexpr uint8_t AUDIO_RTP_PT_FEC = 127U;

struct AudioSenderConfig {
    uint32_t channels = 2U;   // 2 (stereo), 6 (5.1), or 8 (7.1)
    uint32_t bitrateBps = 0U; // 0 -> default (128k stereo / 256k 5.1 / 320k 7.1)
    bool encryptAudio = false;
    std::array<uint8_t, 16> riKey{};
    uint32_t riKeyId = 0U;
    uint32_t ssrc = 0x53415441U;
    std::string pingPayload = "SATAUDPING000001";
};

class GameStreamAudioSender {
  public:
    GameStreamAudioSender();
    ~GameStreamAudioSender();
    GameStreamAudioSender(const GameStreamAudioSender&) = delete;
    GameStreamAudioSender& operator=(const GameStreamAudioSender&) = delete;

    // Allocates Opus (or Opus Multistream for 5.1/7.1) encoder & binds AES-CBC key once.
    bool configure(const AudioSenderConfig& config);

    bool openUdpSocket(const std::string& bindHost, uint16_t port);
    void closeUdpSocket();
    uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }
    bool hasPeer() const noexcept { return hasPeer_.load(std::memory_order_acquire); }

    void setPacketSink(RawPacketSinkFn sink, void* user) noexcept;

    bool pollClientPing() noexcept;
    bool acceptPingPayload(const uint8_t* data, size_t len) const noexcept;

    // Hot path: encodes 240 frames (5 ms @ 48 kHz) of interleaved float PCM
    // (2, 6, or 8 channels in Vorbis/Opus layout), optionally AES-128-CBC
    // encrypts, sends RTP data packet, and emits 2 RS(6,4) parity packets every
    // 4th frame. ZERO locks, ZERO heap allocations!
    // Returns number of UDP packets emitted (1 on shards 0..2, 3 on shard 3).
    size_t sendPcm5ms(const float* interleavedPcm, size_t totalSamples) noexcept;

    // Hot path: transmits an already-encoded 5 ms Opus frame through the exact
    // same AES-128-CBC + RS(6,4) pipeline. ZERO locks, ZERO heap allocations!
    size_t sendOpusFrame(const uint8_t* opusData, size_t opusLen) noexcept;

    uint32_t configuredChannels() const noexcept { return config_.channels; }

  private:
    bool encryptAudioCbc(uint16_t rtpSeq, const uint8_t* plain, size_t plainLen, uint8_t* out,
                         size_t outCap, size_t& outLen) noexcept;
    size_t emitFecParityPair() noexcept;
    void emitPacket(const uint8_t* data, size_t len) noexcept;

    struct CodecCryptoImpl;
    std::unique_ptr<CodecCryptoImpl> impl_;

    screen::GfMultiplyAdd gfMulAdd_ = screen::gfMultiplyAddScalar;
    AudioSenderConfig config_{};
    std::array<char, 16> expectedPing_{};
    size_t expectedPingLen_ = 0U;

    uint16_t rtpSeq_ = 0U;
    uint32_t rtpTimestamp_ = 0U;
    uint16_t blockBaseSeq_ = 0U;
    uint32_t blockBaseTimestamp_ = 0U;
    size_t blockIndex_ = 0U;
    uint16_t blockMaxPayloadLen_ = 0U;

    // Pre-allocated RS(6,4) slab + encode/TX scratch buffers (zero steady-state allocs).
    std::array<std::array<uint8_t, AUDIO_MAX_WIRE_PAYLOAD>, AUDIO_FEC_TOTAL_SHARDS> fecSlab_{};
    std::array<uint8_t, AUDIO_MAX_WIRE_PAYLOAD> opusScratch_{};
    std::array<uint8_t, AUDIO_RTP_HEADER_BYTES + AUDIO_FEC_HEADER_BYTES + AUDIO_MAX_WIRE_PAYLOAD>
        txBuf_{};

    std::atomic<RawPacketSinkFn> sinkFn_{nullptr};
    std::atomic<void*> sinkUser_{nullptr};
    std::atomic<uint32_t> sinkInFlight_{0U};

    std::atomic<intptr_t> udpSock_{-1};
    std::atomic<uint16_t> boundPort_{0};
    std::atomic<bool> hasPeer_{false};
    std::array<uint64_t, 4> peerAddrStorage_{};
    uint32_t peerAddrLen_ = 0U;
};

} // namespace satellite::gamestream
