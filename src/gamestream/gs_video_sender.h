// SPDX-License-Identifier: LGPL-3.0-or-later

// Zero-lock, zero-steady-state-allocation Video UDP (47998) sender:
//   - 12B RTP + 4B reserved + 16B NV_VIDEO_PACKET + 8B frame header on shard 0
//   - Pre-allocated slab supporting up to 4x255 GF(2^8) Cauchy RS blocks
//   - Reuses Satellite's SIMD GfMultiplyAdd kernel (NEON / SSSE3 / AVX2)
//   - Optional SS_ENC_VIDEO AES-128-GCM using pre-allocated EVP_CIPHER_CTX
//   - Live lock-free ABR & LTR feedback engine reacting to Moonlight 0x5502 packets
#pragma once

#include "adapters/screen/gf_kernel.h"
#include "gamestream/gs_types.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace satellite::gamestream {

inline constexpr size_t VIDEO_RTP_HEADER_BYTES = 12U;
inline constexpr size_t VIDEO_RESERVED_BYTES = 4U;
inline constexpr size_t NV_VIDEO_HEADER_BYTES = 16U;
inline constexpr size_t VIDEO_FRAME_HEADER_BYTES = 8U;
inline constexpr size_t VIDEO_MAX_FEC_BLOCKS = 4U;
inline constexpr size_t VIDEO_MAX_SHARDS_PER_BLOCK = 255U;
inline constexpr size_t VIDEO_MAX_SHARD_PAYLOAD_BYTES = 1440U;
inline constexpr size_t VIDEO_GCM_TAG_BYTES = 16U;

inline constexpr uint8_t NV_FLAG_CONTAINS_PIC_DATA = 0x01U;
inline constexpr uint8_t NV_FLAG_END_OF_FRAME = 0x02U;
inline constexpr uint8_t NV_FLAG_START_OF_FRAME = 0x04U;

struct VideoSenderConfig {
    uint32_t packetSize = 1392U;
    uint32_t minBitrateKbps = 5000U;
    uint32_t maxBitrateKbps = 20000U;
    uint32_t initialBitrateKbps = 20000U;
    bool fecEnabled = true;
    uint32_t minParityShards = 2U;
    uint32_t baseFecPercent = 20U;
    bool encryptVideo = false;
    std::array<uint8_t, 16> riKey{};
    uint32_t riKeyId = 0U;
    uint32_t ssrc = 0x53415456U;
    std::string pingPayload = "SATVIDPING000001";
};

struct AbrLtrSnapshot {
    uint32_t targetBitrateKbps = 0U;
    uint8_t fecPercent = 20U;
    uint32_t lastConfirmedLtrFrame = 0U;
    bool hasConfirmedLtrFrame = false;
    uint64_t cleanFrames = 0U;
    uint64_t fecRecoveredFrames = 0U;
    uint64_t unrecoverableFrames = 0U;
};

// Zero-allocation function-pointer packet sink (avoids std::function heap allocs).
using RawPacketSinkFn = void (*)(void* user, const uint8_t* data, size_t len) noexcept;

class GameStreamVideoSender {
  public:
    GameStreamVideoSender();
    ~GameStreamVideoSender();
    GameStreamVideoSender(const GameStreamVideoSender&) = delete;
    GameStreamVideoSender& operator=(const GameStreamVideoSender&) = delete;

    // Configures stream parameters & binds AES-128-GCM key once (control plane).
    bool configure(const VideoSenderConfig& config);

    // Optional UDP socket bind for live streaming (port 0 for ephemeral test port).
    bool openUdpSocket(const std::string& bindHost, uint16_t port);
    void closeUdpSocket();
    uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }
    bool hasPeer() const noexcept { return hasPeer_.load(std::memory_order_acquire); }

    // Registers an optional direct packet sink (used for deterministic tests or
    // custom transport injection without touching sockets). Drains any in-flight
    // sink invocation before updating or clearing the callback/context pair.
    void setPacketSink(RawPacketSinkFn sink, void* user) noexcept;

    // Polls non-blocking UDP socket for incoming client NAT hole-punch pings
    // (`[16B X-SS-Ping-Payload][u32 LE seq]`) to latch peer endpoint. Zero allocs.
    bool pollClientPing() noexcept;

    // Validates a raw ping payload directly (zero allocs).
    bool acceptPingPayload(const uint8_t* data, size_t len) const noexcept;

    // Hot path: packetizes one encoded video access unit (H.264/HEVC/AV1/PyroWave),
    // generates SIMD GF(2^8) Cauchy RS shards across up to 4 blocks, optionally
    // encrypts with pre-allocated AES-128-GCM ctx, and transmits via sink/UDP.
    // ZERO locks, ZERO heap allocations!
    // Returns number of UDP packets emitted (0 on invalid input).
    size_t sendFrame(uint32_t frameIndex, uint32_t rtpTimestamp90k, const uint8_t* frameData,
                     size_t frameSize, bool isKeyframe, uint16_t hostLatencyTenthsMs = 0U) noexcept;

    // Hot path: reacts to 0x5502 Frame FEC Status, 0x0301 RFI, and 0x0302 IDR
    // requests with lock-free atomic updates to ABR bitrate, FEC%, and LTR ack.
    void onVideoFeedback(const VideoFeedbackEvent& event) noexcept;

    AbrLtrSnapshot abrSnapshot() const noexcept;
    bool consumeIdrRequest() noexcept;
    bool consumeRfiRequest(uint64_t& firstLostOut, uint64_t& lastLostOut) noexcept;

  private:
    bool encryptShardPayload(uint16_t rtpSeq, const uint8_t* plain, size_t plainLen, uint8_t* out,
                             size_t& outLen) noexcept;
    void ensureParityMatrix(size_t dataShards, size_t parityShards) noexcept;
    void handleFrameFecStatus(const VideoFeedbackEvent& event) noexcept;
    void flushPacketBatch() noexcept;

    static constexpr size_t TX_BATCH_CAPACITY = 32U;

    struct CryptoImpl;
    std::unique_ptr<CryptoImpl> crypto_;

    screen::GfMultiplyAdd gfMulAdd_ = screen::gfMultiplyAddScalar;
    VideoSenderConfig config_{};
    std::array<char, 16> expectedPing_{};
    size_t expectedPingLen_ = 0U;

    // Pre-allocated single-block slab (255 x 1440 = 367,200 B), cached Vandermonde
    // parity matrix (max 255 x 255), and batch TX buffers (zero steady-state allocs).
    std::unique_ptr<uint8_t[]> blockSlab_;
    std::unique_ptr<uint8_t[]> parityMat_;
    size_t cachedParityK_ = 0U;
    size_t cachedParityM_ = 0U;
    std::array<uint8_t, 2048> plainShardBuf_{};
    std::array<std::array<uint8_t, 2048>, TX_BATCH_CAPACITY> txBatchBuf_{};
    std::array<size_t, TX_BATCH_CAPACITY> txBatchLen_{};
    size_t txBatchCount_ = 0U;

    uint16_t rtpSeq_ = 0U;
    uint32_t streamPacketIndex_ = 0U;

    std::atomic<RawPacketSinkFn> sinkFn_{nullptr};
    std::atomic<void*> sinkUser_{nullptr};
    std::atomic<uint32_t> sinkInFlight_{0U};

    std::atomic<intptr_t> udpSock_{-1};
    std::atomic<uint16_t> boundPort_{0};
    std::atomic<bool> hasPeer_{false};
    std::array<uint64_t, 4> peerAddrStorage_{};
    uint32_t peerAddrLen_ = 0U;

    // Lock-free ABR & LTR state (updated by control RX thread, read by video TX thread).
    struct PaddedBitrate {
        std::array<uint8_t, 64> pad{};
        std::atomic<uint32_t> value{20000U};
    };
    PaddedBitrate targetBitrateKbps_{};
    std::atomic<uint32_t> minBitrateKbps_{5000U};
    std::atomic<uint32_t> maxBitrateKbps_{20000U};
    std::atomic<uint32_t> baseFecPercent_{20U};
    std::atomic<uint8_t> currentFecPercent_{20U};
    std::atomic<uint32_t> lastConfirmedLtrFrame_{0U};
    std::atomic<bool> hasConfirmedLtrFrame_{false};
    std::atomic<bool> idrRequested_{false};
    std::atomic<bool> rfiRequested_{false};
    std::atomic<uint64_t> rfiFirstLost_{0U};
    std::atomic<uint64_t> rfiLastLost_{0U};
    std::atomic<uint32_t> cleanStreak_{0U};
    std::atomic<uint64_t> cleanFrames_{0U};
    std::atomic<uint64_t> fecRecoveredFrames_{0U};
    std::atomic<uint64_t> unrecoverableFrames_{0U};
};

} // namespace satellite::gamestream
