// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/sctp_codec.h"

#include "core/bits.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <utility>

namespace satellite::cast {
namespace {

constexpr std::size_t SCTP_COOKIE_BYTES = 56U;
constexpr std::size_t SCTP_INIT_FIXED_BYTES = 20U;
constexpr std::size_t SCTP_CTRL_QUEUE_SLOTS = 16U;
constexpr std::size_t SCTP_RX_DELIVER_SLOTS = 8U;
constexpr std::size_t SCTP_RX_BITMAP_BITS = 256U;
constexpr std::uint8_t SCTP_FAST_REXMIT_GAP_THRESHOLD = 3U;
constexpr std::uint32_t CRC32C_INITIAL = 0xFFFFFFFFU;
constexpr std::uint32_t CRC32C_POLY = 0x82F63B78U; // Castagnoli (RFC 3309 / RFC 4960)

constexpr std::array<std::uint32_t, 256> makeCrc32cTable() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0U; i < 256U; ++i) {
        std::uint32_t c = i;
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            c = ((c & 1U) != 0U) ? (CRC32C_POLY ^ (c >> 1U)) : (c >> 1U);
        }
        table[i] = c;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> CRC32C_TABLE = makeCrc32cTable();

std::uint32_t crc32cUpdate(std::uint32_t crc, const std::uint8_t* data, std::size_t size) noexcept {
    for (std::size_t i = 0U; i < size; ++i) {
        crc = CRC32C_TABLE[(crc ^ bits::u32(data[i])) & 0xFFU] ^ (crc >> 8U);
    }
    return crc;
}

constexpr std::uint32_t crc32cFinalize(std::uint32_t crc) noexcept { return ~crc; }

constexpr std::size_t pad4(std::size_t n) noexcept { return (n + 3U) & ~std::size_t{3U}; }

constexpr bool tsnLess(std::uint32_t a, std::uint32_t b) noexcept {
    return bits::asInt32(a - b) < 0;
}

constexpr bool tsnLessOrEq(std::uint32_t a, std::uint32_t b) noexcept {
    return bits::asInt32(a - b) <= 0;
}

struct TxChunkSlot {
    bool occupied = false;
    bool acked = false;
    bool abandoned = false;
    bool inFlight = false;
    bool queuedForSend = false;
    std::uint32_t tsn = 0U;
    std::uint32_t msgId = 0U;
    std::uint16_t streamId = 0U;
    std::uint16_t streamSeq = 0U;
    std::uint32_t ppid = 0U;
    std::uint8_t flags = 0U;
    bool partialRetransmit = false;
    std::uint16_t maxRetransmits = 0U;
    std::uint16_t retransmitCount = 0U;
    std::uint8_t gapReports = 0U;
    std::uint64_t lastSentUs = 0U;
    std::uint16_t payloadLen = 0U;
    std::array<std::uint8_t, SCTP_TX_SLOT_CAPACITY> payload{};
};

struct RxFragmentSlot {
    bool occupied = false;
    std::uint32_t tsn = 0U;
    std::uint16_t streamId = 0U;
    std::uint16_t streamSeq = 0U;
    std::uint32_t ppid = 0U;
    std::uint8_t flags = 0U;
    std::uint16_t payloadLen = 0U;
    std::array<std::uint8_t, SCTP_TX_SLOT_CAPACITY> payload{};
};

struct RxDeliveredMessage {
    SctpMessageMeta meta{};
    std::size_t length = 0U;
    std::array<std::uint8_t, SCTP_MAX_MESSAGE_BYTES> payload{};
};

struct CtrlPacketSlot {
    std::size_t length = 0U;
    std::array<std::uint8_t, SCTP_MAX_DATAGRAM_BYTES> data{};
};

struct ParsedInit {
    std::uint32_t initiateTag = 0U;
    std::uint32_t aRwnd = 0U;
    std::uint16_t outStreams = 0U;
    std::uint16_t inStreams = 0U;
    std::uint32_t initialTsn = 0U;
    bool supportsForwardTsn = false;
    const std::uint8_t* stateCookie = nullptr;
    std::size_t stateCookieLen = 0U;
};

bool parseInitParams(const std::uint8_t* chunk, std::size_t chunkLen, ParsedInit& out) noexcept {
    if (chunkLen < SCTP_INIT_FIXED_BYTES) return false;
    out.initiateTag = bits::loadBe32(chunk + 4U);
    out.aRwnd = bits::loadBe32(chunk + 8U);
    out.outStreams = bits::loadBe16(chunk + 12U);
    out.inStreams = bits::loadBe16(chunk + 14U);
    out.initialTsn = bits::loadBe32(chunk + 16U);
    if (out.initiateTag == 0U || out.outStreams == 0U || out.inStreams == 0U) return false;

    std::size_t pos = SCTP_INIT_FIXED_BYTES;
    while (pos + 4U <= chunkLen) {
        const std::uint16_t pType = bits::loadBe16(chunk + pos);
        const std::size_t pLen = bits::loadBe16(chunk + pos + 2U);
        if (pLen < 4U || pos + pLen > chunkLen) return false;
        if (pType == SCTP_PARAM_FORWARD_TSN_SUPPORTED) {
            out.supportsForwardTsn = true;
        } else if (pType == SCTP_PARAM_SUPPORTED_EXTENSIONS) {
            for (std::size_t i = 4U; i < pLen; ++i) {
                if (chunk[pos + i] == SCTP_CHUNK_FORWARD_TSN) out.supportsForwardTsn = true;
            }
        } else if (pType == SCTP_PARAM_STATE_COOKIE) {
            out.stateCookie = chunk + pos + 4U;
            out.stateCookieLen = pLen - 4U;
        }
        const std::size_t step = pad4(pLen);
        if (pos + step > chunkLen) break;
        pos += step;
    }
    return true;
}

void writeSctpPacketHeader(std::uint8_t* dst, std::uint16_t srcPort, std::uint16_t dstPort,
                           std::uint32_t vtag) noexcept {
    bits::storeBe16(dst, srcPort);
    bits::storeBe16(dst + 2U, dstPort);
    bits::storeBe32(dst + 4U, vtag);
    bits::storeBe32(dst + 8U, 0U);
}

std::size_t appendInitCommonAndExtensions(std::uint8_t* dst, std::uint8_t chunkType,
                                          const SctpConfig& cfg, const std::uint8_t* cookie,
                                          std::size_t cookieLen) noexcept {
    dst[0] = chunkType;
    dst[1] = 0U;
    bits::storeBe32(dst + 4U, cfg.localInitiateTag);
    bits::storeBe32(dst + 8U, cfg.localArwnd);
    bits::storeBe16(dst + 12U, cfg.maxOutStreams);
    bits::storeBe16(dst + 14U, cfg.maxInStreams);
    bits::storeBe32(dst + 16U, cfg.localInitialTsn);
    std::size_t pos = SCTP_INIT_FIXED_BYTES;
    if (cookie != nullptr && cookieLen > 0U) {
        bits::storeBe16(dst + pos, SCTP_PARAM_STATE_COOKIE);
        bits::storeBe16(dst + pos + 2U, static_cast<std::uint16_t>(4U + cookieLen));
        std::memcpy(dst + pos + 4U, cookie, cookieLen);
        const std::size_t padded = pad4(4U + cookieLen);
        for (std::size_t i = 4U + cookieLen; i < padded; ++i) dst[pos + i] = 0U;
        pos += padded;
    }
    bits::storeBe16(dst + pos, SCTP_PARAM_FORWARD_TSN_SUPPORTED);
    bits::storeBe16(dst + pos + 2U, 4U);
    pos += 4U;
    bits::storeBe16(dst + pos, SCTP_PARAM_SUPPORTED_EXTENSIONS);
    bits::storeBe16(dst + pos + 2U, 5U);
    dst[pos + 4U] = SCTP_CHUNK_FORWARD_TSN;
    dst[pos + 5U] = 0U;
    dst[pos + 6U] = 0U;
    dst[pos + 7U] = 0U;
    const std::size_t unpaddedLen = pos + 5U;
    bits::storeBe16(dst + 2U, static_cast<std::uint16_t>(unpaddedLen));
    return pos + 8U;
}

void buildStatelessCookie(const SctpConfig& cfg, const ParsedInit& peer, std::uint64_t nowUs,
                          std::array<std::uint8_t, SCTP_COOKIE_BYTES>& outCookie) noexcept {
    outCookie.fill(0U);
    bits::storeBe32(outCookie.data(), peer.initiateTag);
    bits::storeBe32(outCookie.data() + 4U, cfg.localInitiateTag);
    bits::storeBe32(outCookie.data() + 8U, peer.initialTsn);
    bits::storeBe32(outCookie.data() + 12U, cfg.localInitialTsn);
    bits::storeBe32(outCookie.data() + 16U, peer.aRwnd);
    bits::storeBe16(outCookie.data() + 20U, std::min(cfg.maxOutStreams, peer.inStreams));
    bits::storeBe16(outCookie.data() + 22U, std::min(cfg.maxInStreams, peer.outStreams));
    outCookie[24] = peer.supportsForwardTsn ? 1U : 0U;
    bits::storeBe64(outCookie.data() + 28U, nowUs);
    const Sha1Digest mac = hmacSha1(std::span<const std::uint8_t>(cfg.cookieSecret),
                                    std::span<const std::uint8_t>(outCookie.data(), 36U));
    std::memcpy(outCookie.data() + 36U, mac.data(), mac.size());
}

void shiftBitmapLeft(std::array<std::uint64_t, 4>& bitmap, std::uint32_t shift) noexcept {
    if (shift == 0U) return;
    if (shift >= SCTP_RX_BITMAP_BITS) {
        bitmap.fill(0U);
        return;
    }
    const std::size_t wordShift = shift / 64U;
    const unsigned bitShift = shift % 64U;
    for (std::size_t i = 0U; i < 4U; ++i) {
        const std::size_t src = i + wordShift;
        std::uint64_t val = src < 4U ? bitmap[src] : 0ULL;
        if (bitShift != 0U) {
            val >>= bitShift;
            if (src + 1U < 4U) val |= bitmap[src + 1U] << (64U - bitShift);
        }
        bitmap[i] = val;
    }
}

bool getBitmapBit(const std::array<std::uint64_t, 4>& bitmap, std::uint32_t bit) noexcept {
    if (bit >= SCTP_RX_BITMAP_BITS) return false;
    return ((bitmap[bit / 64U] >> (bit % 64U)) & 1ULL) != 0ULL;
}

void setBitmapBit(std::array<std::uint64_t, 4>& bitmap, std::uint32_t bit) noexcept {
    if (bit >= SCTP_RX_BITMAP_BITS) return;
    bitmap[bit / 64U] |= (1ULL << (bit % 64U));
}

RxFragmentSlot* findRxFragment(std::array<RxFragmentSlot, SCTP_RX_FRAG_SLOTS>& frags,
                               std::uint32_t tsn) noexcept {
    for (RxFragmentSlot& f : frags) {
        if (f.occupied && f.tsn == tsn) return &f;
    }
    return nullptr;
}

TxChunkSlot* findNextQueuedSlot(std::array<TxChunkSlot, SCTP_TX_RING_SLOTS>& txRing,
                                std::uint32_t& txNextUnsentTsn, std::uint32_t txNextTsn) noexcept {
    while (tsnLess(txNextUnsentTsn, txNextTsn)) {
        TxChunkSlot& slot = txRing[txNextUnsentTsn % SCTP_TX_RING_SLOTS];
        if (slot.occupied && slot.queuedForSend && !slot.acked && !slot.abandoned) return &slot;
        ++txNextUnsentTsn;
    }
    return nullptr;
}

} // namespace

struct SctpAssociation::Pools {
    std::array<TxChunkSlot, SCTP_TX_RING_SLOTS> txRing{};
    std::array<RxFragmentSlot, SCTP_RX_FRAG_SLOTS> rxFrags{};
    std::array<SctpDataChannel, SCTP_MAX_CHANNELS> channels{};
    std::array<CtrlPacketSlot, SCTP_CTRL_QUEUE_SLOTS> ctrlQueue{};
    std::size_t ctrlHead = 0U;
    std::size_t ctrlCount = 0U;
    std::array<RxDeliveredMessage, SCTP_RX_DELIVER_SLOTS> delivered{};
    std::size_t deliveredHead = 0U;
    std::size_t deliveredCount = 0U;
    std::array<std::uint8_t, SCTP_MAX_MESSAGE_BYTES> reasmScratch{};
};

std::uint32_t crc32c(const std::uint8_t* data, std::size_t size) noexcept {
    if (data == nullptr && size > 0U) return 0U;
    return crc32cFinalize(crc32cUpdate(CRC32C_INITIAL, data, size));
}

std::uint32_t computeSctpChecksum(const std::uint8_t* packet, std::size_t size) noexcept {
    if (packet == nullptr || size < SCTP_COMMON_HEADER_BYTES) return 0U;
    constexpr std::array<std::uint8_t, 4> ZERO_CRC{0U, 0U, 0U, 0U};
    std::uint32_t crc = CRC32C_INITIAL;
    crc = crc32cUpdate(crc, packet, 8U);
    crc = crc32cUpdate(crc, ZERO_CRC.data(), ZERO_CRC.size());
    if (size > SCTP_COMMON_HEADER_BYTES) {
        crc = crc32cUpdate(crc, packet + SCTP_COMMON_HEADER_BYTES, size - SCTP_COMMON_HEADER_BYTES);
    }
    return crc32cFinalize(crc);
}

bool verifySctpChecksum(const std::uint8_t* packet, std::size_t size) noexcept {
    if (packet == nullptr || size < SCTP_COMMON_HEADER_BYTES) return false;
    const std::uint32_t stored = bits::loadLe32(packet + 8U);
    return stored == computeSctpChecksum(packet, size);
}

void stampSctpChecksum(std::uint8_t* packet, std::size_t size) noexcept {
    if (packet == nullptr || size < SCTP_COMMON_HEADER_BYTES) return;
    bits::storeLe32(packet + 8U, computeSctpChecksum(packet, size));
}

SctpAssociation::SctpAssociation(SctpConfig config) : pools_(std::make_unique<Pools>()) {
    reset(config);
}

SctpAssociation::~SctpAssociation() = default;
SctpAssociation::SctpAssociation(SctpAssociation&&) noexcept = default;
SctpAssociation& SctpAssociation::operator=(SctpAssociation&&) noexcept = default;

void SctpAssociation::clearPools() noexcept {
    for (TxChunkSlot& slot : pools_->txRing) slot.occupied = false;
    for (RxFragmentSlot& frag : pools_->rxFrags) frag.occupied = false;
    for (SctpDataChannel& ch : pools_->channels) ch = SctpDataChannel{};
    pools_->ctrlHead = 0U;
    pools_->ctrlCount = 0U;
    pools_->deliveredHead = 0U;
    pools_->deliveredCount = 0U;
}

void SctpAssociation::reset(SctpConfig config) noexcept {
    config_ = config;
    if (config_.localInitiateTag == 0U) config_.localInitiateTag = 1U;
    state_ = SctpState::Closed;
    peerInitiateTag_ = 0U;
    peerArwnd_ = 262144U;
    effectivePeerRwnd_ = 262144U;
    outStreams_ = config_.maxOutStreams;
    inStreams_ = config_.maxInStreams;
    peerSupportsForwardTsn_ = false;
    txBaseTsn_ = config_.localInitialTsn;
    txNextTsn_ = config_.localInitialTsn;
    txNextUnsentTsn_ = config_.localInitialTsn;
    txAdvPeerAckPoint_ = config_.localInitialTsn - 1U;
    txLastCumAck_ = config_.localInitialTsn - 1U;
    hasTxCumAck_ = false;
    txInFlightBytes_ = 0U;
    txQueuedBytes_ = 0U;
    cwnd_ = SCTP_INITIAL_CWND;
    ssthresh_ = SCTP_MAX_CWND;
    srttUs_ = 0ULL;
    rttvarUs_ = 0ULL;
    currentRtoUs_ = config_.rtoUs;
    hasRttSample_ = false;
    lastCwndReductionUs_ = 0U;
    hasCwndReduction_ = false;
    lastForwardTsnSentUs_ = 0U;
    forwardTsnPending_ = false;
    rxCumTsn_ = 0U;
    rxCumInitialized_ = false;
    rxBitmap_.fill(0U);
    sackPending_ = false;
    stats_ = SctpStats{};
    clearPools();
}

bool SctpAssociation::queueControlPacket(std::uint32_t vtag, const std::uint8_t* chunkData,
                                         std::size_t chunkBytes) noexcept {
    const std::size_t padded = pad4(chunkBytes);
    if (pools_->ctrlCount >= SCTP_CTRL_QUEUE_SLOTS ||
        SCTP_COMMON_HEADER_BYTES + padded > SCTP_MAX_DATAGRAM_BYTES) {
        return false;
    }
    const std::size_t idx = (pools_->ctrlHead + pools_->ctrlCount) % SCTP_CTRL_QUEUE_SLOTS;
    CtrlPacketSlot& slot = pools_->ctrlQueue[idx];
    writeSctpPacketHeader(slot.data.data(), config_.localPort, config_.remotePort, vtag);
    std::memcpy(slot.data.data() + SCTP_COMMON_HEADER_BYTES, chunkData, chunkBytes);
    for (std::size_t i = chunkBytes; i < padded; ++i) {
        slot.data[SCTP_COMMON_HEADER_BYTES + i] = 0U;
    }
    slot.length = SCTP_COMMON_HEADER_BYTES + padded;
    stampSctpChecksum(slot.data.data(), slot.length);
    ++pools_->ctrlCount;
    return true;
}

bool SctpAssociation::initiate(std::uint64_t /*nowUs*/) noexcept {
    if (state_ != SctpState::Closed) return false;
    std::array<std::uint8_t, 64> chunk{};
    const std::size_t chunkBytes =
        appendInitCommonAndExtensions(chunk.data(), SCTP_CHUNK_INIT, config_, nullptr, 0U);
    if (!queueControlPacket(0U, chunk.data(), chunkBytes)) return false;
    state_ = SctpState::CookieWait;
    return true;
}

bool SctpAssociation::initiateShutdown(std::uint64_t /*nowUs*/) noexcept {
    if (state_ != SctpState::Established) return false;
    std::array<std::uint8_t, 8> chunk{};
    chunk[0] = SCTP_CHUNK_SHUTDOWN;
    chunk[1] = 0U;
    bits::storeBe16(chunk.data() + 2U, 8U);
    bits::storeBe32(chunk.data() + 4U, rxCumTsn_);
    if (!queueControlPacket(peerInitiateTag_, chunk.data(), chunk.size())) return false;
    state_ = SctpState::ShutdownSent;
    return true;
}

SctpDataChannel* SctpAssociation::findOrCreateChannel(std::uint16_t streamId) noexcept {
    SctpDataChannel* freeSlot = nullptr;
    for (SctpDataChannel& ch : pools_->channels) {
        if (ch.active && ch.streamId == streamId) return &ch;
        if (!ch.active && freeSlot == nullptr) freeSlot = &ch;
    }
    if (freeSlot != nullptr) {
        *freeSlot = SctpDataChannel{};
        freeSlot->active = true;
        freeSlot->streamId = streamId;
    }
    return freeSlot;
}

const SctpDataChannel* SctpAssociation::findChannelByStream(std::uint16_t streamId) const noexcept {
    for (const SctpDataChannel& ch : pools_->channels) {
        if (ch.active && ch.streamId == streamId) return &ch;
    }
    return nullptr;
}

const SctpDataChannel* SctpAssociation::findChannelByLabel(std::string_view label) const noexcept {
    for (const SctpDataChannel& ch : pools_->channels) {
        if (ch.active && ch.labelView() == label) return &ch;
    }
    return nullptr;
}

bool SctpAssociation::openDataChannel(std::uint16_t streamId, std::string_view label,
                                      std::uint8_t channelType, std::uint32_t reliabilityParam,
                                      std::uint16_t priority, std::uint64_t nowUs) noexcept {
    if (state_ != SctpState::Established || label.size() > 64U) return false;
    SctpDataChannel* const ch = findOrCreateChannel(streamId);
    if (ch == nullptr) return false;
    ch->open = false;
    ch->channelType = channelType;
    ch->reliabilityParam = reliabilityParam;
    ch->priority = priority;
    ch->unordered = bits::anySet(bits::u32(channelType), 0x80U);
    ch->partialRetransmit = (bits::u32(channelType) & 0x7FU) == DCEP_CH_PARTIAL_REXMIT_ORDERED;
    ch->maxRetransmits =
        static_cast<std::uint16_t>(std::min<std::uint32_t>(reliabilityParam, 0xFFFFU));
    ch->labelLen = label.size();
    if (!label.empty()) std::memcpy(ch->label.data(), label.data(), label.size());

    std::array<std::uint8_t, 80> openMsg{};
    openMsg[0] = DCEP_MSG_OPEN;
    openMsg[1] = channelType;
    bits::storeBe16(openMsg.data() + 2U, priority);
    bits::storeBe32(openMsg.data() + 4U, reliabilityParam);
    bits::storeBe16(openMsg.data() + 8U, static_cast<std::uint16_t>(label.size()));
    bits::storeBe16(openMsg.data() + 10U, 0U);
    if (!label.empty()) std::memcpy(openMsg.data() + 12U, label.data(), label.size());
    const std::uint16_t ssn = ch->nextOutSsn++;
    return enqueueDataChunks(streamId, SCTP_PPID_DCEP, false, false, 0U, ssn, openMsg.data(),
                             12U + label.size(), nowUs);
}

bool SctpAssociation::enqueueDataChunks(std::uint16_t streamId, std::uint32_t ppid, bool unordered,
                                        bool partialRexmit, std::uint16_t maxRexmits,
                                        std::uint16_t streamSeq, const std::uint8_t* payload,
                                        std::size_t size, std::uint64_t nowUs) noexcept {
    const std::size_t chunkCount =
        (size + SCTP_MAX_USER_DATA_BYTES - 1U) / SCTP_MAX_USER_DATA_BYTES;
    const std::uint32_t usedSlots = txNextTsn_ - txBaseTsn_;
    if (chunkCount == 0U || static_cast<std::size_t>(usedSlots) + chunkCount > SCTP_TX_RING_SLOTS) {
        return false;
    }
    const std::uint32_t msgId = txNextTsn_;
    for (std::size_t i = 0U; i < chunkCount; ++i) {
        const std::uint32_t tsn = txNextTsn_++;
        TxChunkSlot& slot = pools_->txRing[tsn % SCTP_TX_RING_SLOTS];
        const std::size_t offset = i * SCTP_MAX_USER_DATA_BYTES;
        const std::size_t len = std::min(SCTP_MAX_USER_DATA_BYTES, size - offset);
        slot.occupied = true;
        slot.acked = false;
        slot.abandoned = false;
        slot.inFlight = false;
        slot.queuedForSend = true;
        slot.tsn = tsn;
        slot.msgId = msgId;
        slot.streamId = streamId;
        slot.streamSeq = unordered ? 0U : streamSeq;
        slot.ppid = ppid;
        const std::uint32_t flagBits = (unordered ? bits::u32(SCTP_DATA_FLAG_U) : 0U) |
                                       (i == 0U ? bits::u32(SCTP_DATA_FLAG_B) : 0U) |
                                       (i + 1U == chunkCount ? bits::u32(SCTP_DATA_FLAG_E) : 0U);
        slot.flags = bits::lowByte(flagBits);
        slot.partialRetransmit = partialRexmit;
        slot.maxRetransmits = maxRexmits;
        slot.retransmitCount = 0U;
        slot.gapReports = 0U;
        slot.lastSentUs = nowUs;
        slot.payloadLen = static_cast<std::uint16_t>(len);
        txQueuedBytes_ += slot.payloadLen;
        std::memcpy(slot.payload.data(), payload + offset, len);
    }
    return true;
}

bool SctpAssociation::canEnqueueChunks(std::size_t chunkCount) const noexcept {
    if (state_ != SctpState::Established || chunkCount == 0U) return false;
    const std::uint32_t usedSlots = txNextTsn_ - txBaseTsn_;
    return chunkCount <= SCTP_TX_RING_SLOTS - static_cast<std::size_t>(usedSlots);
}

bool SctpAssociation::sendMessage(std::uint16_t streamId, std::uint32_t ppid,
                                  const std::uint8_t* payload, std::size_t size,
                                  std::uint64_t nowUs) noexcept {
    if (state_ != SctpState::Established || size > SCTP_MAX_MESSAGE_BYTES) return false;
    if (payload == nullptr && size > 0U) return false;
    std::uint8_t emptyDummy = 0U;
    if (size == 0U) {
        if (ppid == SCTP_PPID_STRING) ppid = SCTP_PPID_STRING_EMPTY;
        if (ppid == SCTP_PPID_BINARY) ppid = SCTP_PPID_BINARY_EMPTY;
        payload = &emptyDummy;
        size = 1U;
    }
    SctpDataChannel* const ch = findOrCreateChannel(streamId);
    const bool isDcep = (ppid == SCTP_PPID_DCEP);
    const bool unordered = (!isDcep && ch != nullptr) ? ch->unordered : false;
    const bool partial = (!isDcep && ch != nullptr) ? ch->partialRetransmit : false;
    const std::uint16_t maxRexmits = (!isDcep && ch != nullptr) ? ch->maxRetransmits : 0U;
    const std::uint16_t ssn = (!unordered && ch != nullptr) ? ch->nextOutSsn : 0U;
    if (!enqueueDataChunks(streamId, ppid, unordered, partial, maxRexmits, ssn, payload, size,
                           nowUs)) {
        return false;
    }
    if (!unordered && ch != nullptr) ++ch->nextOutSsn;
    return true;
}

bool SctpAssociation::handleInitChunk(const std::uint8_t* chunk, std::size_t chunkLen,
                                      std::uint64_t nowUs) noexcept {
    ParsedInit parsed{};
    if (!parseInitParams(chunk, chunkLen, parsed)) return false;
    std::array<std::uint8_t, SCTP_COOKIE_BYTES> cookie{};
    buildStatelessCookie(config_, parsed, nowUs, cookie);
    std::array<std::uint8_t, 128> ackChunk{};
    const std::size_t ackBytes = appendInitCommonAndExtensions(
        ackChunk.data(), SCTP_CHUNK_INIT_ACK, config_, cookie.data(), cookie.size());
    return queueControlPacket(parsed.initiateTag, ackChunk.data(), ackBytes);
}

bool SctpAssociation::handleInitAckChunk(const std::uint8_t* chunk, std::size_t chunkLen) noexcept {
    if (state_ != SctpState::CookieWait) return false;
    ParsedInit parsed{};
    if (!parseInitParams(chunk, chunkLen, parsed) || parsed.stateCookie == nullptr ||
        parsed.stateCookieLen == 0U || parsed.stateCookieLen > 512U) {
        return false;
    }
    peerInitiateTag_ = parsed.initiateTag;
    peerArwnd_ = parsed.aRwnd;
    effectivePeerRwnd_ = parsed.aRwnd;
    outStreams_ = std::min(config_.maxOutStreams, parsed.inStreams);
    inStreams_ = std::min(config_.maxInStreams, parsed.outStreams);
    peerSupportsForwardTsn_ = parsed.supportsForwardTsn;
    rxCumTsn_ = parsed.initialTsn - 1U;
    rxCumInitialized_ = true;
    rxBitmap_.fill(0U);

    std::array<std::uint8_t, 520> echoChunk{};
    echoChunk[0] = SCTP_CHUNK_COOKIE_ECHO;
    echoChunk[1] = 0U;
    bits::storeBe16(echoChunk.data() + 2U, static_cast<std::uint16_t>(4U + parsed.stateCookieLen));
    std::memcpy(echoChunk.data() + 4U, parsed.stateCookie, parsed.stateCookieLen);
    if (!queueControlPacket(peerInitiateTag_, echoChunk.data(), 4U + parsed.stateCookieLen)) {
        return false;
    }
    state_ = SctpState::CookieEchoed;
    return true;
}

bool SctpAssociation::handleCookieEchoChunk(const std::uint8_t* chunk,
                                            std::size_t chunkLen) noexcept {
    if (chunkLen != SCTP_CHUNK_HEADER_BYTES + SCTP_COOKIE_BYTES) return false;
    const std::uint8_t* const cookie = chunk + SCTP_CHUNK_HEADER_BYTES;
    const Sha1Digest expected = hmacSha1(std::span<const std::uint8_t>(config_.cookieSecret),
                                         std::span<const std::uint8_t>(cookie, 36U));
    if (!constantTimeEqual(std::span<const std::uint8_t>(expected),
                           std::span<const std::uint8_t>(cookie + 36U, SHA1_DIGEST_BYTES))) {
        return false;
    }
    if (bits::loadBe32(cookie + 4U) != config_.localInitiateTag) return false;

    peerInitiateTag_ = bits::loadBe32(cookie);
    rxCumTsn_ = bits::loadBe32(cookie + 8U) - 1U;
    rxCumInitialized_ = true;
    rxBitmap_.fill(0U);
    peerArwnd_ = bits::loadBe32(cookie + 16U);
    effectivePeerRwnd_ = peerArwnd_;
    outStreams_ = bits::loadBe16(cookie + 20U);
    inStreams_ = bits::loadBe16(cookie + 22U);
    peerSupportsForwardTsn_ = (cookie[24] != 0U);
    state_ = SctpState::Established;

    const std::array<std::uint8_t, 4> cookieAck{SCTP_CHUNK_COOKIE_ACK, 0U, 0U, 4U};
    return queueControlPacket(peerInitiateTag_, cookieAck.data(), cookieAck.size());
}

bool SctpAssociation::handleCookieAckChunk() noexcept {
    if (state_ != SctpState::CookieEchoed) return false;
    state_ = SctpState::Established;
    return true;
}

bool SctpAssociation::handleHeartbeatChunk(const std::uint8_t* chunk,
                                           std::size_t chunkLen) noexcept {
    if (chunkLen < SCTP_CHUNK_HEADER_BYTES || chunkLen > 512U) return false;
    std::array<std::uint8_t, 512> ack{};
    std::memcpy(ack.data(), chunk, chunkLen);
    ack[0] = SCTP_CHUNK_HEARTBEAT_ACK;
    return queueControlPacket(peerInitiateTag_, ack.data(), chunkLen);
}

void SctpAssociation::advanceRxCumTsn() noexcept {
    while ((rxBitmap_[0] & 1ULL) != 0ULL) {
        ++rxCumTsn_;
        shiftBitmapLeft(rxBitmap_, 1U);
    }
}

void SctpAssociation::recordRxTsn(std::uint32_t tsn) noexcept {
    if (!rxCumInitialized_) {
        rxCumTsn_ = tsn;
        rxCumInitialized_ = true;
        return;
    }
    if (tsnLessOrEq(tsn, rxCumTsn_)) return;
    const std::uint32_t diff = tsn - rxCumTsn_;
    if (diff == 1U) {
        ++rxCumTsn_;
        shiftBitmapLeft(rxBitmap_, 1U);
        advanceRxCumTsn();
        return;
    }
    if (diff <= SCTP_RX_BITMAP_BITS) setBitmapBit(rxBitmap_, diff - 1U);
}

bool SctpAssociation::pushDeliveredMessage(const SctpMessageMeta& meta, const std::uint8_t* payload,
                                           std::size_t len) noexcept {
    if (pools_->deliveredCount >= SCTP_RX_DELIVER_SLOTS || len > SCTP_MAX_MESSAGE_BYTES) {
        return false;
    }
    const std::size_t idx =
        (pools_->deliveredHead + pools_->deliveredCount) % SCTP_RX_DELIVER_SLOTS;
    RxDeliveredMessage& slot = pools_->delivered[idx];
    slot.meta = meta;
    slot.length = len;
    if (len > 0U && payload != nullptr) std::memcpy(slot.payload.data(), payload, len);
    ++pools_->deliveredCount;
    return true;
}

void SctpAssociation::handleDcepMessage(std::uint16_t streamId, const std::uint8_t* payload,
                                        std::size_t len, std::uint64_t nowUs) noexcept {
    if (len == 0U) return;
    const std::uint8_t msgType = payload[0];
    if (msgType == DCEP_MSG_ACK) {
        SctpDataChannel* const ch = findOrCreateChannel(streamId);
        if (ch != nullptr) ch->open = true;
        return;
    }
    if (msgType != DCEP_MSG_OPEN || len < 12U) return;
    const std::uint8_t chType = payload[1];
    const std::uint16_t prio = bits::loadBe16(payload + 2U);
    const std::uint32_t relParam = bits::loadBe32(payload + 4U);
    const std::size_t labelLen = bits::loadBe16(payload + 8U);
    const std::size_t protoLen = bits::loadBe16(payload + 10U);
    if (12U + labelLen + protoLen > len) return;
    SctpDataChannel* const ch = findOrCreateChannel(streamId);
    if (ch == nullptr) return;
    ch->open = true;
    ch->channelType = chType;
    ch->reliabilityParam = relParam;
    ch->priority = prio;
    ch->unordered = bits::anySet(bits::u32(chType), 0x80U);
    ch->partialRetransmit = (bits::u32(chType) & 0x7FU) == DCEP_CH_PARTIAL_REXMIT_ORDERED;
    ch->maxRetransmits = static_cast<std::uint16_t>(std::min<std::uint32_t>(relParam, 0xFFFFU));
    ch->labelLen = std::min<std::size_t>(labelLen, ch->label.size());
    if (ch->labelLen > 0U) std::memcpy(ch->label.data(), payload + 12U, ch->labelLen);

    const std::uint8_t ackByte = DCEP_MSG_ACK;
    const std::uint16_t ackSsn = ch->nextOutSsn++;
    enqueueDataChunks(streamId, SCTP_PPID_DCEP, false, false, 0U, ackSsn, &ackByte, 1U, nowUs);
}

void SctpAssociation::handleCompletedMessage(const SctpMessageMeta& meta,
                                             const std::uint8_t* payload, std::size_t len,
                                             std::uint64_t nowUs) noexcept {
    if (meta.ppid == SCTP_PPID_DCEP) {
        handleDcepMessage(meta.streamId, payload, len, nowUs);
        return;
    }
    SctpMessageMeta adjusted = meta;
    std::size_t adjustedLen = len;
    if (meta.ppid == SCTP_PPID_STRING_EMPTY) {
        adjusted.ppid = SCTP_PPID_STRING;
        adjustedLen = 0U;
    } else if (meta.ppid == SCTP_PPID_BINARY_EMPTY) {
        adjusted.ppid = SCTP_PPID_BINARY;
        adjustedLen = 0U;
    }
    pushDeliveredMessage(adjusted, payload, adjustedLen);
}

void SctpAssociation::tryCompleteReassembly(std::uint32_t anchorTsn, std::uint64_t nowUs) noexcept {
    if (findRxFragment(pools_->rxFrags, anchorTsn) == nullptr) return;
    std::uint32_t startTsn = anchorTsn;
    for (std::size_t step = 0U; step < SCTP_RX_FRAG_SLOTS; ++step) {
        const RxFragmentSlot* const cur = findRxFragment(pools_->rxFrags, startTsn);
        if (cur == nullptr) return;
        if (bits::anySet(bits::u32(cur->flags), SCTP_DATA_FLAG_B)) break;
        --startTsn;
    }
    std::size_t totalBytes = 0U;
    std::uint32_t tsn = startTsn;
    SctpMessageMeta meta{};
    bool foundEnd = false;
    for (std::size_t step = 0U; step < SCTP_RX_FRAG_SLOTS; ++step) {
        const RxFragmentSlot* const cur = findRxFragment(pools_->rxFrags, tsn);
        if (cur == nullptr || totalBytes + cur->payloadLen > SCTP_MAX_MESSAGE_BYTES) return;
        if (tsn == startTsn) {
            meta = SctpMessageMeta{cur->streamId, cur->streamSeq, cur->ppid,
                                   bits::anySet(bits::u32(cur->flags), SCTP_DATA_FLAG_U)};
        }
        std::memcpy(pools_->reasmScratch.data() + totalBytes, cur->payload.data(), cur->payloadLen);
        totalBytes += cur->payloadLen;
        if (bits::anySet(bits::u32(cur->flags), SCTP_DATA_FLAG_E)) {
            foundEnd = true;
            break;
        }
        ++tsn;
    }
    if (!foundEnd) return;
    for (std::uint32_t clearTsn = startTsn; tsnLessOrEq(clearTsn, tsn); ++clearTsn) {
        if (RxFragmentSlot* const f = findRxFragment(pools_->rxFrags, clearTsn); f != nullptr) {
            f->occupied = false;
        }
    }
    handleCompletedMessage(meta, pools_->reasmScratch.data(), totalBytes, nowUs);
}

void SctpAssociation::deliverOrReassemble(std::uint32_t tsn, std::uint8_t flags,
                                          std::uint16_t streamId, std::uint16_t streamSeq,
                                          std::uint32_t ppid, const std::uint8_t* payload,
                                          std::size_t payloadLen, std::uint64_t nowUs) noexcept {
    const bool isBegin = bits::anySet(bits::u32(flags), SCTP_DATA_FLAG_B);
    const bool isEnd = bits::anySet(bits::u32(flags), SCTP_DATA_FLAG_E);
    if (isBegin && isEnd) {
        const SctpMessageMeta meta{streamId, streamSeq, ppid,
                                   bits::anySet(bits::u32(flags), SCTP_DATA_FLAG_U)};
        handleCompletedMessage(meta, payload, payloadLen, nowUs);
        return;
    }
    if (payloadLen > SCTP_TX_SLOT_CAPACITY) return;
    for (RxFragmentSlot& frag : pools_->rxFrags) {
        if (frag.occupied && frag.tsn == tsn) return;
    }
    for (RxFragmentSlot& frag : pools_->rxFrags) {
        if (!frag.occupied) {
            frag.occupied = true;
            frag.tsn = tsn;
            frag.streamId = streamId;
            frag.streamSeq = streamSeq;
            frag.ppid = ppid;
            frag.flags = flags;
            frag.payloadLen = static_cast<std::uint16_t>(payloadLen);
            std::memcpy(frag.payload.data(), payload, payloadLen);
            tryCompleteReassembly(tsn, nowUs);
            return;
        }
    }
}

bool SctpAssociation::handleDataChunk(const std::uint8_t* chunk, std::size_t chunkLen,
                                      std::uint64_t nowUs) noexcept {
    if (state_ != SctpState::Established || chunkLen < SCTP_DATA_HEADER_BYTES) return false;
    const std::uint8_t flags = chunk[1];
    const std::uint32_t tsn = bits::loadBe32(chunk + 4U);
    const std::uint16_t streamId = bits::loadBe16(chunk + 8U);
    const std::uint16_t streamSeq = bits::loadBe16(chunk + 10U);
    const std::uint32_t ppid = bits::loadBe32(chunk + 12U);
    const std::size_t payloadLen = chunkLen - SCTP_DATA_HEADER_BYTES;
    const bool duplicate = rxCumInitialized_ && (tsnLessOrEq(tsn, rxCumTsn_) ||
                                                 ((tsn - rxCumTsn_) <= SCTP_RX_BITMAP_BITS &&
                                                  getBitmapBit(rxBitmap_, (tsn - rxCumTsn_) - 1U)));
    recordRxTsn(tsn);
    sackPending_ = true;
    if (!duplicate) {
        deliverOrReassemble(tsn, flags, streamId, streamSeq, ppid, chunk + SCTP_DATA_HEADER_BYTES,
                            payloadLen, nowUs);
    }
    return true;
}

void SctpAssociation::updateRtoFromSample(std::uint64_t rttUs) noexcept {
    constexpr std::uint64_t RTO_MAX_FLOOR_US = 1000000ULL;
    const std::uint64_t rtoMin = config_.rtoUs;
    const std::uint64_t rtoMax = std::max<std::uint64_t>(config_.rtoUs * 8ULL, RTO_MAX_FLOOR_US);
    if (!hasRttSample_) {
        srttUs_ = rttUs;
        rttvarUs_ = rttUs / 2ULL;
        hasRttSample_ = true;
    } else {
        const std::uint64_t diff = srttUs_ > rttUs ? (srttUs_ - rttUs) : (rttUs - srttUs_);
        rttvarUs_ = ((3ULL * rttvarUs_) + diff) / 4ULL;
        srttUs_ = ((7ULL * srttUs_) + rttUs) / 8ULL;
    }
    currentRtoUs_ = std::clamp<std::uint64_t>(srttUs_ + (4ULL * rttvarUs_), rtoMin, rtoMax);
}

void SctpAssociation::ackUpToTsn(std::uint32_t cumAck, std::uint64_t nowUs,
                                 std::uint32_t& outNewlyAckedBytes) noexcept {
    outNewlyAckedBytes = 0U;
    bool gotRtt = false;
    std::uint64_t rttSampleUs = 0ULL;
    while (tsnLess(txBaseTsn_, txNextTsn_) && tsnLessOrEq(txBaseTsn_, cumAck)) {
        TxChunkSlot& slot = pools_->txRing[txBaseTsn_ % SCTP_TX_RING_SLOTS];
        if (slot.occupied) {
            if (!slot.acked && !slot.abandoned) {
                outNewlyAckedBytes += slot.payloadLen;
                if (slot.inFlight && slot.retransmitCount == 0U && nowUs >= slot.lastSentUs) {
                    rttSampleUs = nowUs - slot.lastSentUs;
                    gotRtt = true;
                }
            }
            if (slot.queuedForSend) {
                txQueuedBytes_ =
                    txQueuedBytes_ >= slot.payloadLen ? (txQueuedBytes_ - slot.payloadLen) : 0U;
                slot.queuedForSend = false;
            }
            if (slot.inFlight) {
                txInFlightBytes_ =
                    txInFlightBytes_ >= slot.payloadLen ? (txInFlightBytes_ - slot.payloadLen) : 0U;
                slot.inFlight = false;
            }
            slot.occupied = false;
        }
        ++txBaseTsn_;
    }
    if (tsnLess(txNextUnsentTsn_, txBaseTsn_)) txNextUnsentTsn_ = txBaseTsn_;
    if (gotRtt) updateRtoFromSample(rttSampleUs);
    if (tsnLess(txAdvPeerAckPoint_, cumAck)) txAdvPeerAckPoint_ = cumAck;
    if (tsnLessOrEq(txAdvPeerAckPoint_, cumAck)) forwardTsnPending_ = false;
    if (tsnLess(txBaseTsn_, txNextTsn_) &&
        pools_->txRing[txBaseTsn_ % SCTP_TX_RING_SLOTS].abandoned) {
        advancePeerAckPoint();
    }
}

void SctpAssociation::abandonMessageById(std::uint32_t msgId) noexcept {
    for (std::uint32_t tsn = txBaseTsn_; tsnLess(tsn, txNextTsn_); ++tsn) {
        TxChunkSlot& slot = pools_->txRing[tsn % SCTP_TX_RING_SLOTS];
        if (!slot.occupied || slot.msgId != msgId) continue;
        slot.abandoned = true;
        if (slot.queuedForSend) {
            txQueuedBytes_ =
                txQueuedBytes_ >= slot.payloadLen ? (txQueuedBytes_ - slot.payloadLen) : 0U;
            slot.queuedForSend = false;
        }
        if (slot.inFlight) {
            txInFlightBytes_ =
                txInFlightBytes_ >= slot.payloadLen ? (txInFlightBytes_ - slot.payloadLen) : 0U;
            slot.inFlight = false;
        }
    }
}

bool SctpAssociation::isMessageSettled(std::uint32_t startTsn,
                                       std::uint32_t& outNextTsn) const noexcept {
    const std::uint32_t msgId = pools_->txRing[startTsn % SCTP_TX_RING_SLOTS].msgId;
    std::uint32_t cur = startTsn;
    while (tsnLess(cur, txNextTsn_)) {
        const TxChunkSlot& s = pools_->txRing[cur % SCTP_TX_RING_SLOTS];
        if (!s.occupied || s.msgId != msgId || (!s.acked && !s.abandoned)) return false;
        ++cur;
        if (bits::anySet(bits::u32(s.flags), SCTP_DATA_FLAG_E)) {
            outNextTsn = cur;
            return true;
        }
    }
    return false;
}

void SctpAssociation::advancePeerAckPoint() noexcept {
    std::uint32_t adv = txBaseTsn_;
    std::uint32_t safeEnd = txBaseTsn_;
    bool sawAbandoned = false;
    while (tsnLess(adv, txNextTsn_)) {
        const TxChunkSlot& slot = pools_->txRing[adv % SCTP_TX_RING_SLOTS];
        if (!slot.occupied) break;
        if (slot.abandoned) {
            sawAbandoned = true;
            ++adv;
            safeEnd = adv;
            continue;
        }
        if (slot.acked) {
            std::uint32_t nextMsgTsn = adv;
            if (!isMessageSettled(adv, nextMsgTsn)) break;
            adv = nextMsgTsn;
            if (sawAbandoned) safeEnd = adv;
            continue;
        }
        break;
    }
    if (sawAbandoned && safeEnd != txBaseTsn_) {
        const std::uint32_t newPoint = safeEnd - 1U;
        if (tsnLess(txAdvPeerAckPoint_, newPoint)) {
            txAdvPeerAckPoint_ = newPoint;
            if (peerSupportsForwardTsn_) forwardTsnPending_ = true;
        }
    }
}

void SctpAssociation::processGapAckBlocks(std::uint32_t cumAck, std::uint32_t highestSacked,
                                          std::uint64_t nowUs) noexcept {
    for (std::uint32_t tsn = txBaseTsn_; tsnLess(tsn, txNextTsn_); ++tsn) {
        if (!tsnLess(tsn, highestSacked)) break;
        TxChunkSlot& slot = pools_->txRing[tsn % SCTP_TX_RING_SLOTS];
        if (!slot.occupied || slot.acked || slot.abandoned || slot.queuedForSend ||
            !slot.inFlight) {
            continue;
        }
        if (tsnLessOrEq(tsn, cumAck)) continue;
        ++slot.gapReports;
        if (slot.gapReports < SCTP_FAST_REXMIT_GAP_THRESHOLD) continue;
        if (slot.partialRetransmit && slot.retransmitCount >= slot.maxRetransmits) {
            abandonMessageById(slot.msgId);
            advancePeerAckPoint();
            continue;
        }
        slot.queuedForSend = true;
        if (tsnLess(tsn, txNextUnsentTsn_)) txNextUnsentTsn_ = tsn;
        txQueuedBytes_ += slot.payloadLen;
        slot.inFlight = false;
        slot.gapReports = 0U;
        ++slot.retransmitCount;
        ++stats_.fastRetransmits;
        txInFlightBytes_ =
            txInFlightBytes_ >= slot.payloadLen ? (txInFlightBytes_ - slot.payloadLen) : 0U;
        if (!hasCwndReduction_ || nowUs >= lastCwndReductionUs_ + currentRtoUs_) {
            cwnd_ = std::max(SCTP_MIN_CWND, cwnd_ / 2U);
            ssthresh_ = cwnd_;
            lastCwndReductionUs_ = nowUs;
            hasCwndReduction_ = true;
        }
    }
}

void SctpAssociation::applySackGapRange(std::uint32_t gStart, std::uint32_t gEnd,
                                        std::uint32_t& outNewlyAckedBytes,
                                        std::uint32_t& outHighestSacked) noexcept {
    for (std::uint32_t tsn = gStart; tsnLessOrEq(tsn, gEnd); ++tsn) {
        if (tsnLess(tsn, txBaseTsn_) || !tsnLess(tsn, txNextTsn_)) continue;
        TxChunkSlot& slot = pools_->txRing[tsn % SCTP_TX_RING_SLOTS];
        if (slot.occupied && !slot.acked) {
            slot.acked = true;
            if (slot.queuedForSend) {
                txQueuedBytes_ =
                    txQueuedBytes_ >= slot.payloadLen ? (txQueuedBytes_ - slot.payloadLen) : 0U;
                slot.queuedForSend = false;
            }
            if (slot.inFlight) {
                txInFlightBytes_ =
                    txInFlightBytes_ >= slot.payloadLen ? (txInFlightBytes_ - slot.payloadLen) : 0U;
                slot.inFlight = false;
            }
            outNewlyAckedBytes += slot.payloadLen;
        }
        if (tsnLess(outHighestSacked, tsn)) outHighestSacked = tsn;
    }
}

bool SctpAssociation::handleSackChunk(const std::uint8_t* chunk, std::size_t chunkLen,
                                      std::uint64_t nowUs) noexcept {
    if (state_ != SctpState::Established || chunkLen < 16U) return false;
    const std::uint32_t cumAck = bits::loadBe32(chunk + 4U);
    const std::uint32_t aRwnd = bits::loadBe32(chunk + 8U);
    const std::uint16_t numGaps = bits::loadBe16(chunk + 12U);
    if (16U + (static_cast<std::size_t>(numGaps) * 4U) > chunkLen) return false;
    ++stats_.sacksReceived;
    if (hasTxCumAck_ && tsnLess(cumAck, txLastCumAck_)) return true;
    hasTxCumAck_ = true;
    txLastCumAck_ = cumAck;
    peerArwnd_ = aRwnd;
    effectivePeerRwnd_ = aRwnd;

    std::uint32_t newlyAcked = 0U;
    ackUpToTsn(cumAck, nowUs, newlyAcked);
    std::uint32_t highestSacked = cumAck;
    for (std::uint16_t g = 0U; g < numGaps; ++g) {
        const std::size_t gapOff = 16U + (static_cast<std::size_t>(g) * 4U);
        const std::uint16_t startOff = bits::loadBe16(chunk + gapOff);
        const std::uint16_t endOff = bits::loadBe16(chunk + gapOff + 2U);
        if (startOff == 0U || endOff < startOff) continue;
        applySackGapRange(cumAck + startOff, cumAck + endOff, newlyAcked, highestSacked);
    }
    if (newlyAcked > 0U) cwnd_ = std::min(SCTP_MAX_CWND, cwnd_ + newlyAcked);
    if (numGaps > 0U) processGapAckBlocks(cumAck, highestSacked, nowUs);
    return true;
}

bool SctpAssociation::handleForwardTsnChunk(const std::uint8_t* chunk,
                                            std::size_t chunkLen) noexcept {
    if (state_ != SctpState::Established || chunkLen < 8U) return false;
    const std::uint32_t newCumTsn = bits::loadBe32(chunk + 4U);
    ++stats_.forwardTsnsReceived;
    if (!rxCumInitialized_ || tsnLess(rxCumTsn_, newCumTsn)) {
        const std::uint32_t delta = rxCumInitialized_ ? (newCumTsn - rxCumTsn_) : 0U;
        rxCumTsn_ = newCumTsn;
        rxCumInitialized_ = true;
        shiftBitmapLeft(rxBitmap_, delta);
        advanceRxCumTsn();
    }
    for (RxFragmentSlot& frag : pools_->rxFrags) {
        if (frag.occupied && tsnLessOrEq(frag.tsn, newCumTsn)) frag.occupied = false;
    }
    sackPending_ = true;
    return true;
}

bool SctpAssociation::handleShutdownChunk() noexcept {
    if (state_ != SctpState::Established && state_ != SctpState::ShutdownSent) return false;
    const std::array<std::uint8_t, 4> ack{SCTP_CHUNK_SHUTDOWN_ACK, 0U, 0U, 4U};
    queueControlPacket(peerInitiateTag_, ack.data(), ack.size());
    state_ = SctpState::Closed;
    return true;
}

bool SctpAssociation::handleShutdownAckChunk() noexcept {
    const std::array<std::uint8_t, 4> comp{SCTP_CHUNK_SHUTDOWN_COMPLETE, 0U, 0U, 4U};
    queueControlPacket(peerInitiateTag_, comp.data(), comp.size());
    state_ = SctpState::Closed;
    return true;
}

bool SctpAssociation::dispatchChunk(std::uint8_t type, const std::uint8_t* chunk,
                                    std::size_t chunkLen, std::uint32_t vtag,
                                    std::uint64_t nowUs) noexcept {
    switch (type) {
    case SCTP_CHUNK_INIT:
        return vtag == 0U && handleInitChunk(chunk, chunkLen, nowUs);
    case SCTP_CHUNK_INIT_ACK:
        return vtag == config_.localInitiateTag && handleInitAckChunk(chunk, chunkLen);
    case SCTP_CHUNK_COOKIE_ECHO:
        return vtag == config_.localInitiateTag && handleCookieEchoChunk(chunk, chunkLen);
    case SCTP_CHUNK_COOKIE_ACK:
        return vtag == config_.localInitiateTag && handleCookieAckChunk();
    case SCTP_CHUNK_HEARTBEAT:
        return vtag == config_.localInitiateTag && handleHeartbeatChunk(chunk, chunkLen);
    case SCTP_CHUNK_HEARTBEAT_ACK:
        return vtag == config_.localInitiateTag;
    case SCTP_CHUNK_DATA:
        return vtag == config_.localInitiateTag && handleDataChunk(chunk, chunkLen, nowUs);
    case SCTP_CHUNK_SACK:
        return vtag == config_.localInitiateTag && handleSackChunk(chunk, chunkLen, nowUs);
    case SCTP_CHUNK_FORWARD_TSN:
        return vtag == config_.localInitiateTag && handleForwardTsnChunk(chunk, chunkLen);
    case SCTP_CHUNK_SHUTDOWN:
        return vtag == config_.localInitiateTag && handleShutdownChunk();
    case SCTP_CHUNK_SHUTDOWN_ACK:
        return vtag == config_.localInitiateTag && handleShutdownAckChunk();
    case SCTP_CHUNK_SHUTDOWN_COMPLETE:
    case SCTP_CHUNK_ABORT:
        state_ = SctpState::Closed;
        return true;
    default:
        return bits::anySet(bits::u32(type), 0x80U);
    }
}

bool SctpAssociation::onInboundPacket(const std::uint8_t* data, std::size_t size,
                                      std::uint64_t nowUs) noexcept {
    if (!verifySctpChecksum(data, size)) return false;
    const std::uint32_t vtag = bits::loadBe32(data + 4U);
    ++stats_.packetsReceived;
    std::size_t pos = SCTP_COMMON_HEADER_BYTES;
    bool handledAny = false;
    while (pos + SCTP_CHUNK_HEADER_BYTES <= size) {
        const std::uint8_t cType = data[pos];
        const std::size_t cLen = bits::loadBe16(data + pos + 2U);
        if (cLen < SCTP_CHUNK_HEADER_BYTES || pos + cLen > size) return false;
        if (!dispatchChunk(cType, data + pos, cLen, vtag, nowUs)) return false;
        handledAny = true;
        const std::size_t step = pad4(cLen);
        if (pos + step >= size) break;
        pos += step;
    }
    return handledAny;
}

void SctpAssociation::checkRtoExpiry(std::uint64_t nowUs) noexcept {
    if (state_ != SctpState::Established || !tsnLess(txBaseTsn_, txNextTsn_)) return;
    bool anyTimedOut = false;
    for (std::uint32_t tsn = txBaseTsn_; tsnLess(tsn, txNextTsn_); ++tsn) {
        TxChunkSlot& slot = pools_->txRing[tsn % SCTP_TX_RING_SLOTS];
        if (!slot.occupied || slot.acked || slot.abandoned || !slot.inFlight) continue;
        if (nowUs < slot.lastSentUs + currentRtoUs_) continue;
        if (slot.partialRetransmit && slot.retransmitCount >= slot.maxRetransmits) {
            abandonMessageById(slot.msgId);
            advancePeerAckPoint();
            continue;
        }
        slot.queuedForSend = true;
        if (tsnLess(tsn, txNextUnsentTsn_)) txNextUnsentTsn_ = tsn;
        txQueuedBytes_ += slot.payloadLen;
        slot.inFlight = false;
        slot.gapReports = 0U;
        ++slot.retransmitCount;
        ++stats_.rtoRetransmits;
        txInFlightBytes_ =
            txInFlightBytes_ >= slot.payloadLen ? (txInFlightBytes_ - slot.payloadLen) : 0U;
        anyTimedOut = true;
    }
    if (anyTimedOut) {
        ssthresh_ = std::max(SCTP_MIN_CWND * 2U, cwnd_ / 2U);
        cwnd_ = SCTP_MIN_CWND;
        lastCwndReductionUs_ = nowUs;
        hasCwndReduction_ = true;
    }
    if (peerSupportsForwardTsn_ && hasTxCumAck_ && tsnLess(txLastCumAck_, txAdvPeerAckPoint_) &&
        nowUs >= lastForwardTsnSentUs_ + currentRtoUs_) {
        forwardTsnPending_ = true;
    }
}

bool SctpAssociation::emitForwardTsn(std::uint64_t nowUs, SctpDatagram& outPacket) noexcept {
    std::array<std::pair<std::uint16_t, std::uint16_t>, 32> orderedStreams{};
    std::size_t streamCount = 0U;
    for (std::uint32_t tsn = txBaseTsn_;
         tsnLess(tsn, txNextTsn_) && tsnLessOrEq(tsn, txAdvPeerAckPoint_); ++tsn) {
        const TxChunkSlot& slot = pools_->txRing[tsn % SCTP_TX_RING_SLOTS];
        if (!slot.occupied || !slot.abandoned ||
            bits::anySet(bits::u32(slot.flags), SCTP_DATA_FLAG_U)) {
            continue;
        }
        bool updated = false;
        for (std::size_t i = 0U; i < streamCount; ++i) {
            if (orderedStreams[i].first == slot.streamId) {
                orderedStreams[i].second = slot.streamSeq;
                updated = true;
                break;
            }
        }
        if (!updated && streamCount < orderedStreams.size()) {
            orderedStreams[streamCount++] = {slot.streamId, slot.streamSeq};
        }
    }
    const std::size_t chunkLen = 8U + (streamCount * 4U);
    writeSctpPacketHeader(outPacket.data.data(), config_.localPort, config_.remotePort,
                          peerInitiateTag_);
    std::uint8_t* const chunk = outPacket.data.data() + SCTP_COMMON_HEADER_BYTES;
    chunk[0] = SCTP_CHUNK_FORWARD_TSN;
    chunk[1] = 0U;
    bits::storeBe16(chunk + 2U, static_cast<std::uint16_t>(chunkLen));
    bits::storeBe32(chunk + 4U, txAdvPeerAckPoint_);
    for (std::size_t i = 0U; i < streamCount; ++i) {
        bits::storeBe16(chunk + 8U + (i * 4U), orderedStreams[i].first);
        bits::storeBe16(chunk + 10U + (i * 4U), orderedStreams[i].second);
    }
    outPacket.length = SCTP_COMMON_HEADER_BYTES + chunkLen;
    outPacket.timestampUs = nowUs;
    stampSctpChecksum(outPacket.data.data(), outPacket.length);
    lastForwardTsnSentUs_ = nowUs;
    forwardTsnPending_ = false;
    ++stats_.forwardTsnsSent;
    ++stats_.packetsSent;
    return true;
}

bool SctpAssociation::emitSack(SctpDatagram& outPacket) noexcept {
    std::array<std::pair<std::uint16_t, std::uint16_t>, 32> gaps{};
    std::size_t gapCount = 0U;
    std::uint32_t bit = 0U;
    while (bit < SCTP_RX_BITMAP_BITS && gapCount < gaps.size()) {
        if (!getBitmapBit(rxBitmap_, bit)) {
            ++bit;
            continue;
        }
        const std::uint32_t start = bit + 1U;
        while (bit + 1U < SCTP_RX_BITMAP_BITS && getBitmapBit(rxBitmap_, bit + 1U)) ++bit;
        const std::uint32_t end = bit + 1U;
        gaps[gapCount++] = {static_cast<std::uint16_t>(start), static_cast<std::uint16_t>(end)};
        ++bit;
    }
    const std::size_t chunkLen = 16U + (gapCount * 4U);
    writeSctpPacketHeader(outPacket.data.data(), config_.localPort, config_.remotePort,
                          peerInitiateTag_);
    std::uint8_t* const chunk = outPacket.data.data() + SCTP_COMMON_HEADER_BYTES;
    chunk[0] = SCTP_CHUNK_SACK;
    chunk[1] = 0U;
    bits::storeBe16(chunk + 2U, static_cast<std::uint16_t>(chunkLen));
    bits::storeBe32(chunk + 4U, rxCumTsn_);
    bits::storeBe32(chunk + 8U, config_.localArwnd);
    bits::storeBe16(chunk + 12U, static_cast<std::uint16_t>(gapCount));
    bits::storeBe16(chunk + 14U, 0U);
    for (std::size_t i = 0U; i < gapCount; ++i) {
        bits::storeBe16(chunk + 16U + (i * 4U), gaps[i].first);
        bits::storeBe16(chunk + 18U + (i * 4U), gaps[i].second);
    }
    outPacket.length = SCTP_COMMON_HEADER_BYTES + chunkLen;
    stampSctpChecksum(outPacket.data.data(), outPacket.length);
    sackPending_ = false;
    ++stats_.sacksSent;
    ++stats_.packetsSent;
    return true;
}

bool SctpAssociation::emitNextDataChunk(std::uint64_t nowUs, SctpDatagram& outPacket) noexcept {
    if (state_ != SctpState::Established) return false;
    TxChunkSlot* const slotPtr = findNextQueuedSlot(pools_->txRing, txNextUnsentTsn_, txNextTsn_);
    if (slotPtr == nullptr) return false;
    TxChunkSlot& slot = *slotPtr;
    const bool canSendByCwnd = (txInFlightBytes_ == 0U) || (txInFlightBytes_ < cwnd_);
    const bool canSendByRwnd = (txInFlightBytes_ == 0U) || (effectivePeerRwnd_ >= slot.payloadLen);
    if (!canSendByCwnd || !canSendByRwnd) return false;

    const std::size_t chunkLen = SCTP_DATA_HEADER_BYTES + slot.payloadLen;
    const std::size_t padded = pad4(chunkLen);
    writeSctpPacketHeader(outPacket.data.data(), config_.localPort, config_.remotePort,
                          peerInitiateTag_);
    std::uint8_t* const chunk = outPacket.data.data() + SCTP_COMMON_HEADER_BYTES;
    chunk[0] = SCTP_CHUNK_DATA;
    chunk[1] = slot.flags;
    bits::storeBe16(chunk + 2U, static_cast<std::uint16_t>(chunkLen));
    bits::storeBe32(chunk + 4U, slot.tsn);
    bits::storeBe16(chunk + 8U, slot.streamId);
    bits::storeBe16(chunk + 10U, slot.streamSeq);
    bits::storeBe32(chunk + 12U, slot.ppid);
    std::memcpy(chunk + SCTP_DATA_HEADER_BYTES, slot.payload.data(), slot.payloadLen);
    for (std::size_t i = chunkLen; i < padded; ++i) chunk[i] = 0U;
    outPacket.length = SCTP_COMMON_HEADER_BYTES + padded;
    outPacket.timestampUs = nowUs;
    stampSctpChecksum(outPacket.data.data(), outPacket.length);

    slot.queuedForSend = false;
    txNextUnsentTsn_ = slot.tsn + 1U;
    txQueuedBytes_ = txQueuedBytes_ >= slot.payloadLen ? (txQueuedBytes_ - slot.payloadLen) : 0U;
    slot.inFlight = true;
    slot.lastSentUs = nowUs;
    txInFlightBytes_ += slot.payloadLen;
    effectivePeerRwnd_ =
        effectivePeerRwnd_ >= slot.payloadLen ? (effectivePeerRwnd_ - slot.payloadLen) : 0U;
    ++stats_.dataChunksSent;
    ++stats_.packetsSent;
    return true;
}

bool SctpAssociation::pollOutboundPacket(std::uint64_t nowUs, SctpDatagram& outPacket) noexcept {
    if (pools_->ctrlCount > 0U) {
        const CtrlPacketSlot& slot = pools_->ctrlQueue[pools_->ctrlHead];
        std::memcpy(outPacket.data.data(), slot.data.data(), slot.length);
        outPacket.length = slot.length;
        outPacket.timestampUs = nowUs;
        pools_->ctrlHead = (pools_->ctrlHead + 1U) % SCTP_CTRL_QUEUE_SLOTS;
        --pools_->ctrlCount;
        ++stats_.packetsSent;
        return true;
    }
    checkRtoExpiry(nowUs);
    if (forwardTsnPending_) return emitForwardTsn(nowUs, outPacket);
    if (sackPending_) return emitSack(outPacket);
    return emitNextDataChunk(nowUs, outPacket);
}

bool SctpAssociation::pollInboundMessage(SctpMessageMeta& outMeta, std::uint8_t* dst,
                                         std::size_t cap, std::size_t& outLen) noexcept {
    if (pools_->deliveredCount == 0U) return false;
    const RxDeliveredMessage& slot = pools_->delivered[pools_->deliveredHead];
    if (slot.length > cap || (slot.length > 0U && dst == nullptr)) return false;
    outMeta = slot.meta;
    outLen = slot.length;
    if (slot.length > 0U) std::memcpy(dst, slot.payload.data(), slot.length);
    pools_->deliveredHead = (pools_->deliveredHead + 1U) % SCTP_RX_DELIVER_SLOTS;
    --pools_->deliveredCount;
    return true;
}

} // namespace satellite::cast
