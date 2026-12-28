// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure C++20 RFC 4960 / RFC 3758 / RFC 8832 SCTP association with RFC 4960
// Castagnoli CRC-32C checksums and zero hot-path heap allocations. Sized for
// WebRTC DataChannel ('meta' clock sync and frame telemetry) over DTLS.
#pragma once

#include "core/cast/sha1_hmac.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace satellite::cast {

inline constexpr std::size_t SCTP_COMMON_HEADER_BYTES = 12U;
inline constexpr std::size_t SCTP_CHUNK_HEADER_BYTES = 4U;
inline constexpr std::size_t SCTP_DATA_HEADER_BYTES = 16U;
inline constexpr std::size_t SCTP_MAX_USER_DATA_BYTES = 1180U;
inline constexpr std::size_t SCTP_MAX_DATAGRAM_BYTES = 1500U;
// Downsized pools (~180 KB per Cast lane vs ~2 MB) tailored to control/'meta'
// DataChannels while preserving full RFC 4960/3758/8832 compliance.
inline constexpr std::size_t SCTP_TX_RING_SLOTS = 128U;
inline constexpr std::size_t SCTP_TX_SLOT_CAPACITY = 1200U;
inline constexpr std::size_t SCTP_RX_FRAG_SLOTS = 32U;
inline constexpr std::size_t SCTP_MAX_CHANNELS = 16U;
inline constexpr std::size_t SCTP_MAX_MESSAGE_BYTES = 4096U;
inline constexpr std::uint32_t SCTP_MIN_CWND = 16384U;
inline constexpr std::uint32_t SCTP_INITIAL_CWND = 65536U;
inline constexpr std::uint32_t SCTP_MAX_CWND = 262144U;

inline constexpr std::uint8_t SCTP_CHUNK_DATA = 0x00U;
inline constexpr std::uint8_t SCTP_CHUNK_INIT = 0x01U;
inline constexpr std::uint8_t SCTP_CHUNK_INIT_ACK = 0x02U;
inline constexpr std::uint8_t SCTP_CHUNK_SACK = 0x03U;
inline constexpr std::uint8_t SCTP_CHUNK_HEARTBEAT = 0x04U;
inline constexpr std::uint8_t SCTP_CHUNK_HEARTBEAT_ACK = 0x05U;
inline constexpr std::uint8_t SCTP_CHUNK_ABORT = 0x06U;
inline constexpr std::uint8_t SCTP_CHUNK_SHUTDOWN = 0x07U;
inline constexpr std::uint8_t SCTP_CHUNK_SHUTDOWN_ACK = 0x08U;
inline constexpr std::uint8_t SCTP_CHUNK_ERROR = 0x09U;
inline constexpr std::uint8_t SCTP_CHUNK_COOKIE_ECHO = 0x0AU;
inline constexpr std::uint8_t SCTP_CHUNK_COOKIE_ACK = 0x0BU;
inline constexpr std::uint8_t SCTP_CHUNK_SHUTDOWN_COMPLETE = 0x0EU;
inline constexpr std::uint8_t SCTP_CHUNK_FORWARD_TSN = 0xC0U;

inline constexpr std::uint8_t SCTP_DATA_FLAG_E = 0x01U;
inline constexpr std::uint8_t SCTP_DATA_FLAG_B = 0x02U;
inline constexpr std::uint8_t SCTP_DATA_FLAG_U = 0x04U;

inline constexpr std::uint16_t SCTP_PARAM_STATE_COOKIE = 0x0007U;
inline constexpr std::uint16_t SCTP_PARAM_SUPPORTED_EXTENSIONS = 0x8008U;
inline constexpr std::uint16_t SCTP_PARAM_FORWARD_TSN_SUPPORTED = 0xC000U;

inline constexpr std::uint32_t SCTP_PPID_DCEP = 50U;
inline constexpr std::uint32_t SCTP_PPID_STRING = 51U;
inline constexpr std::uint32_t SCTP_PPID_BINARY = 53U;
inline constexpr std::uint32_t SCTP_PPID_STRING_EMPTY = 56U;
inline constexpr std::uint32_t SCTP_PPID_BINARY_EMPTY = 57U;

inline constexpr std::uint8_t DCEP_MSG_ACK = 0x02U;
inline constexpr std::uint8_t DCEP_MSG_OPEN = 0x03U;

inline constexpr std::uint8_t DCEP_CH_RELIABLE_ORDERED = 0x00U;
inline constexpr std::uint8_t DCEP_CH_PARTIAL_REXMIT_ORDERED = 0x01U;
inline constexpr std::uint8_t DCEP_CH_PARTIAL_TIMED_ORDERED = 0x02U;
inline constexpr std::uint8_t DCEP_CH_RELIABLE_UNORDERED = 0x80U;
inline constexpr std::uint8_t DCEP_CH_PARTIAL_REXMIT_UNORDERED = 0x81U;
inline constexpr std::uint8_t DCEP_CH_PARTIAL_TIMED_UNORDERED = 0x82U;

struct SctpDatagram {
    std::array<std::uint8_t, SCTP_MAX_DATAGRAM_BYTES> data{};
    std::size_t length = 0U;
    std::uint64_t timestampUs = 0ULL;
};

enum class SctpState : std::uint8_t {
    Closed = 0,
    CookieWait = 1,
    CookieEchoed = 2,
    Established = 3,
    ShutdownSent = 4,
};

struct SctpConfig {
    std::uint16_t localPort = 5000U;
    std::uint16_t remotePort = 5000U;
    std::uint32_t localInitiateTag = 0x5A7C1234U;
    std::uint32_t localInitialTsn = 0x00001000U;
    std::uint32_t localArwnd = 262144U;
    std::uint16_t maxOutStreams = 1024U;
    std::uint16_t maxInStreams = 1024U;
    std::array<std::uint8_t, SHA1_DIGEST_BYTES> cookieSecret{
        0x53U, 0x41U, 0x54U, 0x43U, 0x41U, 0x53U, 0x54U, 0x2DU, 0x53U, 0x43U,
        0x54U, 0x50U, 0x2DU, 0x43U, 0x4FU, 0x4FU, 0x4BU, 0x49U, 0x45U, 0x01U};
    std::uint64_t rtoUs = 100000ULL;
};

struct SctpDataChannel {
    bool active = false;
    bool open = false;
    std::uint16_t streamId = 0U;
    std::uint8_t channelType = DCEP_CH_RELIABLE_ORDERED;
    std::uint32_t reliabilityParam = 0U;
    std::uint16_t priority = 0U;
    bool unordered = false;
    bool partialRetransmit = false;
    std::uint16_t maxRetransmits = 0U;
    std::uint16_t nextOutSsn = 0U;
    std::array<char, 64> label{};
    std::size_t labelLen = 0U;

    std::string_view labelView() const noexcept { return {label.data(), labelLen}; }
};

struct SctpMessageMeta {
    std::uint16_t streamId = 0U;
    std::uint16_t streamSeq = 0U;
    std::uint32_t ppid = 0U;
    bool unordered = false;
};

struct SctpStats {
    std::uint64_t packetsSent = 0U;
    std::uint64_t packetsReceived = 0U;
    std::uint64_t dataChunksSent = 0U;
    std::uint64_t fastRetransmits = 0U;
    std::uint64_t rtoRetransmits = 0U;
    std::uint64_t forwardTsnsSent = 0U;
    std::uint64_t forwardTsnsReceived = 0U;
    std::uint64_t sacksSent = 0U;
    std::uint64_t sacksReceived = 0U;
};

// RFC 4960 / RFC 3309 Castagnoli CRC-32C (poly 0x82F63B78) — NEVER IEEE CRC-32.
std::uint32_t crc32c(const std::uint8_t* data, std::size_t size) noexcept;
std::uint32_t computeSctpChecksum(const std::uint8_t* packet, std::size_t size) noexcept;
bool verifySctpChecksum(const std::uint8_t* packet, std::size_t size) noexcept;
void stampSctpChecksum(std::uint8_t* packet, std::size_t size) noexcept;

class SctpAssociation {
  public:
    explicit SctpAssociation(SctpConfig config = {});
    ~SctpAssociation();
    SctpAssociation(SctpAssociation&&) noexcept;
    SctpAssociation& operator=(SctpAssociation&&) noexcept;
    SctpAssociation(const SctpAssociation&) = delete;
    SctpAssociation& operator=(const SctpAssociation&) = delete;

    void reset(SctpConfig config) noexcept;
    bool initiate(std::uint64_t nowUs) noexcept;
    bool initiateShutdown(std::uint64_t nowUs) noexcept;

    bool openDataChannel(std::uint16_t streamId, std::string_view label, std::uint8_t channelType,
                         std::uint32_t reliabilityParam, std::uint16_t priority,
                         std::uint64_t nowUs) noexcept;

    bool sendMessage(std::uint16_t streamId, std::uint32_t ppid, const std::uint8_t* payload,
                     std::size_t size, std::uint64_t nowUs) noexcept;

    bool onInboundPacket(const std::uint8_t* data, std::size_t size, std::uint64_t nowUs) noexcept;

    bool pollOutboundPacket(std::uint64_t nowUs, SctpDatagram& outPacket) noexcept;
    bool pollInboundMessage(SctpMessageMeta& outMeta, std::uint8_t* dst, std::size_t cap,
                            std::size_t& outLen) noexcept;

    SctpState state() const noexcept { return state_; }
    bool peerSupportsForwardTsn() const noexcept { return peerSupportsForwardTsn_; }
    std::uint32_t txInFlightBytes() const noexcept { return txInFlightBytes_; }
    std::uint32_t txQueuedBytes() const noexcept { return txQueuedBytes_; }
    std::uint32_t txPendingBytes() const noexcept { return txQueuedBytes_ + txInFlightBytes_; }
    std::uint32_t cwndBytes() const noexcept { return cwnd_; }
    std::uint32_t ssthreshBytes() const noexcept { return ssthresh_; }
    std::uint64_t currentRtoUs() const noexcept { return currentRtoUs_; }
    static constexpr std::size_t chunksForMessage(std::size_t size) noexcept {
        const std::size_t eff = size == 0U ? 1U : size;
        return (eff + SCTP_MAX_USER_DATA_BYTES - 1U) / SCTP_MAX_USER_DATA_BYTES;
    }
    bool canEnqueueChunks(std::size_t chunkCount) const noexcept;
    const SctpStats& stats() const noexcept { return stats_; }

    const SctpDataChannel* findChannelByStream(std::uint16_t streamId) const noexcept;
    const SctpDataChannel* findChannelByLabel(std::string_view label) const noexcept;

  private:
    struct Pools;

    void clearPools() noexcept;
    SctpDataChannel* findOrCreateChannel(std::uint16_t streamId) noexcept;
    bool queueControlPacket(std::uint32_t vtag, const std::uint8_t* chunkData,
                            std::size_t chunkBytes) noexcept;
    bool handleInitChunk(const std::uint8_t* chunk, std::size_t chunkLen,
                         std::uint64_t nowUs) noexcept;
    bool handleInitAckChunk(const std::uint8_t* chunk, std::size_t chunkLen) noexcept;
    bool handleCookieEchoChunk(const std::uint8_t* chunk, std::size_t chunkLen) noexcept;
    bool handleCookieAckChunk() noexcept;
    bool handleHeartbeatChunk(const std::uint8_t* chunk, std::size_t chunkLen) noexcept;
    bool handleDataChunk(const std::uint8_t* chunk, std::size_t chunkLen,
                         std::uint64_t nowUs) noexcept;
    bool handleSackChunk(const std::uint8_t* chunk, std::size_t chunkLen,
                         std::uint64_t nowUs) noexcept;
    bool handleForwardTsnChunk(const std::uint8_t* chunk, std::size_t chunkLen) noexcept;
    bool handleShutdownChunk() noexcept;
    bool handleShutdownAckChunk() noexcept;
    bool dispatchChunk(std::uint8_t type, const std::uint8_t* chunk, std::size_t chunkLen,
                       std::uint32_t vtag, std::uint64_t nowUs) noexcept;

    void recordRxTsn(std::uint32_t tsn) noexcept;
    void advanceRxCumTsn() noexcept;
    void deliverOrReassemble(std::uint32_t tsn, std::uint8_t flags, std::uint16_t streamId,
                             std::uint16_t streamSeq, std::uint32_t ppid,
                             const std::uint8_t* payload, std::size_t payloadLen,
                             std::uint64_t nowUs) noexcept;
    void tryCompleteReassembly(std::uint32_t anchorTsn, std::uint64_t nowUs) noexcept;
    void handleCompletedMessage(const SctpMessageMeta& meta, const std::uint8_t* payload,
                                std::size_t len, std::uint64_t nowUs) noexcept;
    void handleDcepMessage(std::uint16_t streamId, const std::uint8_t* payload, std::size_t len,
                           std::uint64_t nowUs) noexcept;
    bool pushDeliveredMessage(const SctpMessageMeta& meta, const std::uint8_t* payload,
                              std::size_t len) noexcept;

    void ackUpToTsn(std::uint32_t cumAck, std::uint64_t nowUs,
                    std::uint32_t& outNewlyAckedBytes) noexcept;
    void updateRtoFromSample(std::uint64_t rttUs) noexcept;
    bool isMessageSettled(std::uint32_t startTsn, std::uint32_t& outNextTsn) const noexcept;
    void applySackGapRange(std::uint32_t gStart, std::uint32_t gEnd,
                           std::uint32_t& outNewlyAckedBytes,
                           std::uint32_t& outHighestSacked) noexcept;
    void processGapAckBlocks(std::uint32_t cumAck, std::uint32_t highestSacked,
                             std::uint64_t nowUs) noexcept;
    void abandonMessageById(std::uint32_t msgId) noexcept;
    void advancePeerAckPoint() noexcept;
    void checkRtoExpiry(std::uint64_t nowUs) noexcept;

    bool emitForwardTsn(std::uint64_t nowUs, SctpDatagram& outPacket) noexcept;
    bool emitSack(SctpDatagram& outPacket) noexcept;
    bool emitNextDataChunk(std::uint64_t nowUs, SctpDatagram& outPacket) noexcept;
    bool enqueueDataChunks(std::uint16_t streamId, std::uint32_t ppid, bool unordered,
                           bool partialRexmit, std::uint16_t maxRexmits, std::uint16_t streamSeq,
                           const std::uint8_t* payload, std::size_t size,
                           std::uint64_t nowUs) noexcept;

    SctpConfig config_{};
    SctpState state_ = SctpState::Closed;
    std::uint32_t peerInitiateTag_ = 0U;
    std::uint32_t peerArwnd_ = 262144U;
    std::uint32_t effectivePeerRwnd_ = 262144U;
    std::uint16_t outStreams_ = 1024U;
    std::uint16_t inStreams_ = 1024U;
    bool peerSupportsForwardTsn_ = false;

    std::uint32_t txBaseTsn_ = 0U;
    std::uint32_t txNextTsn_ = 0U;
    std::uint32_t txNextUnsentTsn_ = 0U;
    std::uint32_t txAdvPeerAckPoint_ = 0U;
    std::uint32_t txLastCumAck_ = 0U;
    bool hasTxCumAck_ = false;
    std::uint32_t txInFlightBytes_ = 0U;
    std::uint32_t txQueuedBytes_ = 0U;
    std::uint32_t cwnd_ = SCTP_INITIAL_CWND;
    std::uint32_t ssthresh_ = SCTP_MAX_CWND;
    std::uint64_t srttUs_ = 0ULL;
    std::uint64_t rttvarUs_ = 0ULL;
    std::uint64_t currentRtoUs_ = 100000ULL;
    bool hasRttSample_ = false;
    std::uint64_t lastCwndReductionUs_ = 0U;
    bool hasCwndReduction_ = false;
    std::uint64_t lastForwardTsnSentUs_ = 0U;
    bool forwardTsnPending_ = false;

    std::uint32_t rxCumTsn_ = 0U;
    bool rxCumInitialized_ = false;
    std::array<std::uint64_t, 4> rxBitmap_{};
    bool sackPending_ = false;

    SctpStats stats_{};
    std::unique_ptr<Pools> pools_;
};

} // namespace satellite::cast
