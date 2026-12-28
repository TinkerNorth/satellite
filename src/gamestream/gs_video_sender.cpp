// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_video_sender.h"

#include "core/byte_order.h"
#include "core/screen/gf256.h"
#include "gamestream/gs_rs_fec.h"
#include "net/net_compat.h"

#include <openssl/evp.h>
#include <sodium.h>

#include <algorithm>
#include <cstring>
#include <thread>

namespace satellite::gamestream {
namespace {

constexpr uint8_t MULTI_FEC_FLAGS_BASE = 0x10U;
constexpr uint8_t MIN_FEC_PERCENT = 5U;
constexpr uint8_t MAX_FEC_PERCENT = 50U;
constexpr uint32_t CLEAN_STREAK_FOR_RAMP = 15U;

uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) noexcept {
    if (v < lo) { return lo; }
    if (v > hi) { return hi; }
    return v;
}

} // namespace

struct GameStreamVideoSender::CryptoImpl {
    EVP_CIPHER_CTX* gcmCtx = nullptr;
    std::array<uint8_t, 16> key{};
    uint32_t riKeyId = 0U;
    bool keyBound = false;

    CryptoImpl() : gcmCtx(EVP_CIPHER_CTX_new()) {}
    ~CryptoImpl() {
        if (gcmCtx != nullptr) { EVP_CIPHER_CTX_free(gcmCtx); }
    }

    bool bindKey(const std::array<uint8_t, 16>& k, uint32_t id) noexcept {
        key = k;
        riKeyId = id;
        keyBound = false;
        if (gcmCtx == nullptr) { return false; }
        // Bind AES-128-GCM cipher + key ONCE; hot path only sets 12-byte IV.
        if (EVP_EncryptInit_ex(gcmCtx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(gcmCtx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1 ||
            EVP_EncryptInit_ex(gcmCtx, nullptr, nullptr, key.data(), nullptr) != 1) {
            return false;
        }
        keyBound = true;
        return true;
    }
};

GameStreamVideoSender::GameStreamVideoSender()
    : crypto_(std::make_unique<CryptoImpl>()),
      blockSlab_(
          std::make_unique<uint8_t[]>(VIDEO_MAX_SHARDS_PER_BLOCK * VIDEO_MAX_SHARD_PAYLOAD_BYTES)),
      parityMat_(
          std::make_unique<uint8_t[]>(VIDEO_MAX_SHARDS_PER_BLOCK * VIDEO_MAX_SHARDS_PER_BLOCK)) {
    static const bool sodiumReady = (sodium_init() >= 0);
    (void)sodiumReady;
    gfMulAdd_ = screen::fastestGfKernel().multiplyAdd;
}

GameStreamVideoSender::~GameStreamVideoSender() { closeUdpSocket(); }

bool GameStreamVideoSender::configure(const VideoSenderConfig& config) {
    config_ = config;
    config_.packetSize =
        clampU32(config.packetSize, 512U, static_cast<uint32_t>(VIDEO_MAX_SHARD_PAYLOAD_BYTES));
    config_.minBitrateKbps = std::max<uint32_t>(500U, config.minBitrateKbps);
    config_.maxBitrateKbps = std::max<uint32_t>(config_.minBitrateKbps, config.maxBitrateKbps);
    config_.initialBitrateKbps =
        clampU32(config.initialBitrateKbps, config_.minBitrateKbps, config_.maxBitrateKbps);
    config_.baseFecPercent = clampU32(config.baseFecPercent, MIN_FEC_PERCENT, MAX_FEC_PERCENT);

    expectedPing_.fill(0);
    expectedPingLen_ = std::min<size_t>(config.pingPayload.size(), expectedPing_.size());
    if (expectedPingLen_ > 0U) {
        std::memcpy(expectedPing_.data(), config.pingPayload.data(), expectedPingLen_);
    }

    targetBitrateKbps_.value.store(config_.initialBitrateKbps, std::memory_order_release);
    minBitrateKbps_.store(config_.minBitrateKbps, std::memory_order_release);
    maxBitrateKbps_.store(config_.maxBitrateKbps, std::memory_order_release);
    baseFecPercent_.store(config_.baseFecPercent, std::memory_order_release);
    currentFecPercent_.store(static_cast<uint8_t>(config_.baseFecPercent),
                             std::memory_order_release);
    lastConfirmedLtrFrame_.store(0U, std::memory_order_release);
    hasConfirmedLtrFrame_.store(false, std::memory_order_release);
    idrRequested_.store(false, std::memory_order_release);
    rfiRequested_.store(false, std::memory_order_release);
    cleanStreak_.store(0U, std::memory_order_release);
    cleanFrames_.store(0U, std::memory_order_release);
    fecRecoveredFrames_.store(0U, std::memory_order_release);
    unrecoverableFrames_.store(0U, std::memory_order_release);
    rtpSeq_ = 0U;
    streamPacketIndex_ = 0U;

    if (config_.encryptVideo) { return crypto_->bindKey(config_.riKey, config_.riKeyId); }
    return true;
}

bool GameStreamVideoSender::openUdpSocket(const std::string& bindHost, uint16_t port) {
    closeUdpSocket();
    netInit();
    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) { return false; }

    netDisableUdpConnReset(sock);
    netSetNonBlocking(sock, true);

    const int sendBufBytes = 4 * 1024 * 1024;
    ::setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sendBufBytes),
                 sizeof(sendBufBytes));
    const int dscpVideo = 0x88; // AF41 video DSCP
    ::setsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&dscpVideo),
                 sizeof(dscpVideo));
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE) && defined(NET_SERVICE_TYPE_VI)
    const int serviceType = NET_SERVICE_TYPE_VI;
    ::setsockopt(sock, SOL_SOCKET, SO_NET_SERVICE_TYPE, reinterpret_cast<const char*>(&serviceType),
                 sizeof(serviceType));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bindHost.empty() || bindHost == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, bindHost.c_str(), &addr.sin_addr) != 1) {
        closesocket(sock);
        return false;
    }
    if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(sock);
        return false;
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0) {
        closesocket(sock);
        return false;
    }

    udpSock_.store(static_cast<intptr_t>(sock), std::memory_order_release);
    boundPort_.store(ntohs(bound.sin_port), std::memory_order_release);
    hasPeer_.store(false, std::memory_order_release);
    return true;
}

void GameStreamVideoSender::closeUdpSocket() {
    const auto fd = udpSock_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) { closesocket(static_cast<SOCKET>(fd)); }
    boundPort_.store(0U, std::memory_order_release);
    hasPeer_.store(false, std::memory_order_release);
}

bool GameStreamVideoSender::acceptPingPayload(const uint8_t* data, size_t len) const noexcept {
    if (data == nullptr) { return false; }
    if (len == 4U && std::memcmp(data, "PING", 4U) == 0) { return true; }
    if (len >= 20U && expectedPingLen_ > 0U) {
        return std::memcmp(data, expectedPing_.data(), expectedPingLen_) == 0;
    }
    return false;
}

bool GameStreamVideoSender::pollClientPing() noexcept {
    const auto fd = udpSock_.load(std::memory_order_acquire);
    if (fd < 0) { return false; }
    std::array<uint8_t, 64> rx{};
    sockaddr_in src{};
    socklen_t srcLen = sizeof(src);
    const int n =
        ::recvfrom(static_cast<SOCKET>(fd), reinterpret_cast<char*>(rx.data()),
                   static_cast<int>(rx.size()), 0, reinterpret_cast<sockaddr*>(&src), &srcLen);
    if (n <= 0) { return false; }
    if (!acceptPingPayload(rx.data(), static_cast<size_t>(n))) { return false; }
    if (static_cast<size_t>(srcLen) <= sizeof(peerAddrStorage_)) {
        std::memcpy(peerAddrStorage_.data(), &src, static_cast<size_t>(srcLen));
        peerAddrLen_ = static_cast<uint32_t>(srcLen);
        hasPeer_.store(true, std::memory_order_release);
    }
    return true;
}

bool GameStreamVideoSender::encryptShardPayload(uint16_t rtpSeq, const uint8_t* plain,
                                                size_t plainLen, uint8_t* out,
                                                size_t& outLen) noexcept {
    if (!crypto_->keyBound || crypto_->gcmCtx == nullptr) { return false; }
    std::array<uint8_t, 12> iv{};
    writeLE32(iv.data() + 0, static_cast<uint32_t>(rtpSeq));
    writeLE32(iv.data() + 4, crypto_->riKeyId);
    iv[10] = static_cast<uint8_t>('V');

    if (EVP_EncryptInit_ex(crypto_->gcmCtx, nullptr, nullptr, nullptr, iv.data()) != 1) {
        return false;
    }
    int ctLen = 0;
    if (EVP_EncryptUpdate(crypto_->gcmCtx, out, &ctLen, plain, static_cast<int>(plainLen)) != 1) {
        return false;
    }
    int finalLen = 0;
    if (EVP_EncryptFinal_ex(crypto_->gcmCtx, out + ctLen, &finalLen) != 1) { return false; }
    const auto totalCt = static_cast<size_t>(ctLen) + static_cast<size_t>(finalLen);
    if (EVP_CIPHER_CTX_ctrl(crypto_->gcmCtx, EVP_CTRL_GCM_GET_TAG,
                            static_cast<int>(VIDEO_GCM_TAG_BYTES), out + totalCt) != 1) {
        return false;
    }
    outLen = totalCt + VIDEO_GCM_TAG_BYTES;
    return true;
}

void GameStreamVideoSender::ensureParityMatrix(size_t dataShards, size_t parityShards) noexcept {
    if (parityShards == 0U || dataShards == 0U) { return; }
    if (cachedParityK_ == dataShards && cachedParityM_ == parityShards) { return; }
    if (buildVandermondeParityMatrix(dataShards, parityShards, parityMat_.get())) {
        cachedParityK_ = dataShards;
        cachedParityM_ = parityShards;
    }
}

void GameStreamVideoSender::setPacketSink(RawPacketSinkFn sink, void* user) noexcept {
    sinkFn_.store(nullptr, std::memory_order_seq_cst);
    while (sinkInFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
    sinkUser_.store(user, std::memory_order_relaxed);
    if (sink != nullptr) { sinkFn_.store(sink, std::memory_order_seq_cst); }
}

void GameStreamVideoSender::flushPacketBatch() noexcept {
    const size_t count = txBatchCount_;
    txBatchCount_ = 0U;
    if (count == 0U) { return; }

    if (sinkFn_.load(std::memory_order_acquire) != nullptr) {
        sinkInFlight_.fetch_add(1U, std::memory_order_seq_cst);
        if (const RawPacketSinkFn fn = sinkFn_.load(std::memory_order_seq_cst); fn != nullptr) {
            void* const user = sinkUser_.load(std::memory_order_relaxed);
            for (size_t i = 0U; i < count; ++i) { fn(user, txBatchBuf_[i].data(), txBatchLen_[i]); }
        }
        sinkInFlight_.fetch_sub(1U, std::memory_order_seq_cst);
    }

    const auto fd = udpSock_.load(std::memory_order_acquire);
    if (fd < 0 || !hasPeer_.load(std::memory_order_acquire)) { return; }

#ifdef __linux__
    std::array<mmsghdr, TX_BATCH_CAPACITY> msgs{};
    std::array<iovec, TX_BATCH_CAPACITY> iovs{};
    for (size_t i = 0U; i < count; ++i) {
        iovs[i].iov_base = txBatchBuf_[i].data();
        iovs[i].iov_len = txBatchLen_[i];
        msgs[i].msg_hdr.msg_name = peerAddrStorage_.data();
        msgs[i].msg_hdr.msg_namelen = static_cast<socklen_t>(peerAddrLen_);
        msgs[i].msg_hdr.msg_iov = &iovs[i];
        msgs[i].msg_hdr.msg_iovlen = 1U;
    }
    size_t offset = 0U;
    while (offset < count) {
        const int sent = ::sendmmsg(static_cast<int>(fd), msgs.data() + offset,
                                    static_cast<unsigned int>(count - offset), 0);
        if (sent <= 0) { break; }
        offset += static_cast<size_t>(sent);
    }
#else
    const auto* peerAddr = reinterpret_cast<const sockaddr*>(peerAddrStorage_.data());
    const auto peerLen = static_cast<socklen_t>(peerAddrLen_);
    for (size_t i = 0U; i < count; ++i) {
        ::sendto(static_cast<SOCKET>(fd), reinterpret_cast<const char*>(txBatchBuf_[i].data()),
                 static_cast<int>(txBatchLen_[i]), 0, peerAddr, peerLen);
    }
#endif
}

size_t GameStreamVideoSender::sendFrame(uint32_t frameIndex, uint32_t rtpTimestamp90k,
                                        const uint8_t* frameData, size_t frameSize, bool isKeyframe,
                                        uint16_t hostLatencyTenthsMs) noexcept {
    if (frameData == nullptr || frameSize == 0U) { return 0U; }

    const size_t shardPayloadLen = config_.packetSize;
    const size_t totalPayloadBytes = VIDEO_FRAME_HEADER_BYTES + frameSize;
    const size_t totalDataShards = (totalPayloadBytes + shardPayloadLen - 1U) / shardPayloadLen;

    uint8_t fecPct =
        config_.fecEnabled ? currentFecPercent_.load(std::memory_order_relaxed) : uint8_t{0U};

    // Determine max data shards per block given target FEC% within 255-shard GF(2^8) ceiling.
    size_t maxDataPerBlock = VIDEO_MAX_SHARDS_PER_BLOCK;
    if (fecPct > 0U) {
        maxDataPerBlock = (VIDEO_MAX_SHARDS_PER_BLOCK * 100U) / (100U + size_t{fecPct});
        if (maxDataPerBlock >= VIDEO_MAX_SHARDS_PER_BLOCK) {
            maxDataPerBlock = VIDEO_MAX_SHARDS_PER_BLOCK - 1U;
        }
        if (config_.minParityShards > 0U &&
            maxDataPerBlock + config_.minParityShards > VIDEO_MAX_SHARDS_PER_BLOCK) {
            maxDataPerBlock = VIDEO_MAX_SHARDS_PER_BLOCK - config_.minParityShards;
        }
    }

    size_t blockCount = (totalDataShards + maxDataPerBlock - 1U) / maxDataPerBlock;
    if (blockCount > VIDEO_MAX_FEC_BLOCKS) {
        // Frame exceeds 4-block FEC capacity; disable FEC and cap at 4 x 255 data shards.
        fecPct = 0U;
        maxDataPerBlock = VIDEO_MAX_SHARDS_PER_BLOCK;
        blockCount = (totalDataShards + maxDataPerBlock - 1U) / maxDataPerBlock;
        if (blockCount > VIDEO_MAX_FEC_BLOCKS) { return 0U; }
    }
    if (blockCount == 0U) { blockCount = 1U; }

    // Prepare 8-byte GameStream frame header prepended to shard 0 of block 0.
    std::array<uint8_t, VIDEO_FRAME_HEADER_BYTES> frameHdr{};
    frameHdr[0] = 0x01U;
    frameHdr[1] = isKeyframe ? 0x02U : 0x01U; // 2=IDR, 1=P-frame
    writeLE16(frameHdr.data() + 2, hostLatencyTenthsMs);
    frameHdr[4] = isKeyframe ? 0x01U : 0x00U;

    size_t srcOffset = 0U; // offset into logical [frameHdr(8) || frameData(frameSize)]
    size_t packetsEmitted = 0U;
    size_t remainingDataShards = totalDataShards;

    for (size_t b = 0U; b < blockCount; ++b) {
        const size_t blocksLeft = blockCount - b;
        const size_t blockDataShards = (remainingDataShards + blocksLeft - 1U) / blocksLeft;
        remainingDataShards -= blockDataShards;

        size_t parityShards = 0U;
        if (fecPct > 0U) {
            const size_t scaled = (blockDataShards * size_t{fecPct} + 99U) / 100U;
            parityShards = std::max<size_t>(config_.minParityShards, scaled);
            const size_t maxParity = VIDEO_MAX_SHARDS_PER_BLOCK - blockDataShards;
            parityShards = std::min<size_t>(parityShards, maxParity);
        }

        // Fill data shards in pre-allocated slab (zero-padded to shardPayloadLen for RS math).
        std::array<uint16_t, VIDEO_MAX_SHARDS_PER_BLOCK> dataLens{};
        for (size_t s = 0U; s < blockDataShards; ++s) {
            uint8_t* dst = blockSlab_.get() + (s * VIDEO_MAX_SHARD_PAYLOAD_BYTES);
            const size_t avail =
                srcOffset < totalPayloadBytes ? (totalPayloadBytes - srcOffset) : 0U;
            const size_t copyLen = std::min<size_t>(shardPayloadLen, avail);

            size_t written = 0U;
            if (srcOffset < VIDEO_FRAME_HEADER_BYTES && written < copyLen) {
                const size_t hdrAvail = VIDEO_FRAME_HEADER_BYTES - srcOffset;
                const size_t hdrCopy = std::min<size_t>(hdrAvail, copyLen - written);
                std::memcpy(dst, frameHdr.data() + srcOffset, hdrCopy);
                written += hdrCopy;
                srcOffset += hdrCopy;
            }
            if (written < copyLen) {
                const size_t bodyOff = srcOffset - VIDEO_FRAME_HEADER_BYTES;
                const size_t bodyCopy = copyLen - written;
                std::memcpy(dst + written, frameData + bodyOff, bodyCopy);
                written += bodyCopy;
                srcOffset += bodyCopy;
            }
            if (copyLen < shardPayloadLen) {
                std::memset(dst + copyLen, 0, shardPayloadLen - copyLen);
            }
            dataLens[s] = static_cast<uint16_t>(copyLen);
        }

        // Compute GF(2^8) systematic Vandermonde RS parity rows (0x11D, alpha=2)
        // matching Moonlight / Sunshine / Apollo / Wolf clients using Satellite's SIMD kernel.
        if (parityShards > 0U) {
            ensureParityMatrix(blockDataShards, parityShards);
            for (size_t p = 0U; p < parityShards; ++p) {
                uint8_t* parityDst =
                    blockSlab_.get() + ((blockDataShards + p) * VIDEO_MAX_SHARD_PAYLOAD_BYTES);
                std::memset(parityDst, 0, shardPayloadLen);
                const uint8_t* row = parityMat_.get() + (p * blockDataShards);
                for (size_t s = 0U; s < blockDataShards; ++s) {
                    const uint8_t coeff = row[s];
                    if (coeff == 0U) { continue; }
                    const uint8_t* dataSrc = blockSlab_.get() + (s * VIDEO_MAX_SHARD_PAYLOAD_BYTES);
                    gfMulAdd_(parityDst, dataSrc, shardPayloadLen, coeff);
                }
            }
        }

        const auto multiFecBlocks =
            static_cast<uint8_t>(((b & 0x03U) << 4U) | (((blockCount - 1U) & 0x03U) << 6U));
        const size_t totalShardsInBlock = blockDataShards + parityShards;

        for (size_t idx = 0U; idx < totalShardsInBlock; ++idx) {
            if (txBatchCount_ == TX_BATCH_CAPACITY) { flushPacketBatch(); }
            uint8_t* pktBuf = txBatchBuf_[txBatchCount_].data();

            const uint16_t seq = rtpSeq_++;
            const bool isData = idx < blockDataShards;
            const size_t payloadBytes = isData ? size_t{dataLens[idx]} : shardPayloadLen;
            const uint8_t* shardPtr = blockSlab_.get() + (idx * VIDEO_MAX_SHARD_PAYLOAD_BYTES);

            // 12B RTP header + 4B reserved.
            pktBuf[0] = 0x80U; // V=2
            pktBuf[1] = (isData && b + 1U == blockCount && idx + 1U == blockDataShards)
                            ? 0x80U
                            : 0x00U; // marker on last data shard
            writeBE16(pktBuf + 2, seq);
            writeBE32(pktBuf + 4, rtpTimestamp90k);
            writeBE32(pktBuf + 8, config_.ssrc);
            writeBE32(pktBuf + 12, 0U); // reserved

            // Build 16B NV_VIDEO_PACKET + shard payload.
            uint8_t flags = NV_FLAG_CONTAINS_PIC_DATA;
            if (b == 0U && idx == 0U) { flags |= NV_FLAG_START_OF_FRAME; }
            if (b + 1U == blockCount && isData && idx + 1U == blockDataShards) {
                flags |= NV_FLAG_END_OF_FRAME;
            }
            const uint32_t fecInfo = (static_cast<uint32_t>(idx & 0x3FFU) << 12U) |
                                     (static_cast<uint32_t>(blockDataShards & 0x3FFU) << 22U) |
                                     (static_cast<uint32_t>(fecPct) << 4U);

            const size_t innerLen = NV_VIDEO_HEADER_BYTES + payloadBytes;
            uint8_t* innerDst = config_.encryptVideo
                                    ? plainShardBuf_.data()
                                    : (pktBuf + VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES);

            writeLE32(innerDst + 0, streamPacketIndex_++);
            writeLE32(innerDst + 4, frameIndex);
            innerDst[8] = flags;
            innerDst[9] = 0U;
            innerDst[10] = MULTI_FEC_FLAGS_BASE;
            innerDst[11] = multiFecBlocks;
            writeLE32(innerDst + 12, fecInfo);
            std::memcpy(innerDst + NV_VIDEO_HEADER_BYTES, shardPtr, payloadBytes);

            size_t wireLen = VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES + innerLen;
            if (config_.encryptVideo) {
                size_t encLen = 0U;
                if (!encryptShardPayload(seq, plainShardBuf_.data(), innerLen,
                                         pktBuf + VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES,
                                         encLen)) {
                    continue;
                }
                wireLen = VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES + encLen;
            }

            txBatchLen_[txBatchCount_] = wireLen;
            ++txBatchCount_;
            ++packetsEmitted;
        }
    }

    flushPacketBatch();
    return packetsEmitted;
}

void GameStreamVideoSender::handleFrameFecStatus(const VideoFeedbackEvent& event) noexcept {
    const uint32_t totalData = event.totalDataShards;
    const uint32_t rcvdData = event.receivedDataShards;
    const uint32_t rcvdTotal = rcvdData + uint32_t{event.receivedParityShards};
    if (totalData == 0U) { return; }

    const uint32_t minBw = minBitrateKbps_.load(std::memory_order_acquire);
    const uint32_t maxBw = maxBitrateKbps_.load(std::memory_order_acquire);
    const auto floorFec = static_cast<uint8_t>(baseFecPercent_.load(std::memory_order_acquire));

    if (rcvdData >= totalData && event.missingBeforeHighest == 0U) {
        // Completely clean frame: advance confirmed LTR reference and ramp up smoothly.
        lastConfirmedLtrFrame_.store(event.frameIndex, std::memory_order_release);
        hasConfirmedLtrFrame_.store(true, std::memory_order_release);
        cleanFrames_.fetch_add(1U, std::memory_order_relaxed);

        const uint32_t streak = cleanStreak_.fetch_add(1U, std::memory_order_relaxed) + 1U;
        if ((streak % CLEAN_STREAK_FOR_RAMP) == 0U) {
            const uint32_t curBw = targetBitrateKbps_.value.load(std::memory_order_relaxed);
            const uint32_t step = std::max<uint32_t>(250U, curBw / 20U); // +5%
            targetBitrateKbps_.value.store(clampU32(curBw + step, minBw, maxBw),
                                           std::memory_order_release);

            const uint8_t curFec = currentFecPercent_.load(std::memory_order_relaxed);
            if (curFec > floorFec) {
                const uint8_t eased =
                    curFec >= floorFec + 2U ? static_cast<uint8_t>(curFec - 2U) : floorFec;
                currentFecPercent_.store(eased, std::memory_order_release);
            }
        }
        return;
    }

    if (rcvdTotal >= totalData) {
        // Recovered via FEC: frame is intact (safe LTR anchor!), but tune ABR/FEC.
        lastConfirmedLtrFrame_.store(event.frameIndex, std::memory_order_release);
        hasConfirmedLtrFrame_.store(true, std::memory_order_release);
        cleanStreak_.store(0U, std::memory_order_relaxed);
        fecRecoveredFrames_.fetch_add(1U, std::memory_order_relaxed);

        const uint32_t lostData = totalData > rcvdData ? (totalData - rcvdData) : 0U;
        if (lostData * 20U >= totalData) { // >= 5% shard loss
            const uint8_t curFec = currentFecPercent_.load(std::memory_order_relaxed);
            currentFecPercent_.store(
                static_cast<uint8_t>(std::min<uint32_t>(MAX_FEC_PERCENT, uint32_t{curFec} + 5U)),
                std::memory_order_release);
            const uint32_t curBw = targetBitrateKbps_.value.load(std::memory_order_relaxed);
            targetBitrateKbps_.value.store(clampU32((curBw * 90U) / 100U, minBw, maxBw),
                                           std::memory_order_release);
        }
        return;
    }

    // Unrecoverable frame loss despite FEC -> aggressive ABR pullback + IDR.
    cleanStreak_.store(0U, std::memory_order_relaxed);
    unrecoverableFrames_.fetch_add(1U, std::memory_order_relaxed);
    idrRequested_.store(true, std::memory_order_release);
    const uint32_t curBw = targetBitrateKbps_.value.load(std::memory_order_relaxed);
    targetBitrateKbps_.value.store(clampU32((curBw * 75U) / 100U, minBw, maxBw),
                                   std::memory_order_release);
    const uint8_t curFec = currentFecPercent_.load(std::memory_order_relaxed);
    currentFecPercent_.store(
        static_cast<uint8_t>(std::min<uint32_t>(MAX_FEC_PERCENT, uint32_t{curFec} + 10U)),
        std::memory_order_release);
}

void GameStreamVideoSender::onVideoFeedback(const VideoFeedbackEvent& event) noexcept {
    const auto cutBitrate = [this](uint32_t keepPercent) noexcept {
        const uint32_t minBw = minBitrateKbps_.load(std::memory_order_acquire);
        const uint32_t maxBw = maxBitrateKbps_.load(std::memory_order_acquire);
        const uint32_t cur = targetBitrateKbps_.value.load(std::memory_order_relaxed);
        const uint32_t next = clampU32((cur * keepPercent) / 100U, minBw, maxBw);
        targetBitrateKbps_.value.store(next, std::memory_order_release);
    };
    const auto bumpFec = [this](uint8_t delta) noexcept {
        const uint8_t cur = currentFecPercent_.load(std::memory_order_relaxed);
        const uint8_t next =
            static_cast<uint8_t>(std::min<uint32_t>(MAX_FEC_PERCENT, uint32_t{cur} + delta));
        currentFecPercent_.store(next, std::memory_order_release);
    };

    switch (event.kind) {
    case VideoFeedbackEvent::Kind::RequestIdr:
        idrRequested_.store(true, std::memory_order_release);
        cleanStreak_.store(0U, std::memory_order_relaxed);
        unrecoverableFrames_.fetch_add(1U, std::memory_order_relaxed);
        cutBitrate(75U);
        bumpFec(10U);
        return;

    case VideoFeedbackEvent::Kind::InvalidateRefFrames:
        rfiFirstLost_.store(event.firstLostFrame, std::memory_order_relaxed);
        rfiLastLost_.store(event.lastLostFrame, std::memory_order_relaxed);
        rfiRequested_.store(true, std::memory_order_release);
        cleanStreak_.store(0U, std::memory_order_relaxed);
        cutBitrate(85U);
        bumpFec(5U);
        return;

    case VideoFeedbackEvent::Kind::FrameFecStatus:
        handleFrameFecStatus(event);
        return;
    }
}

AbrLtrSnapshot GameStreamVideoSender::abrSnapshot() const noexcept {
    AbrLtrSnapshot snap;
    snap.targetBitrateKbps = targetBitrateKbps_.value.load(std::memory_order_acquire);
    snap.fecPercent = currentFecPercent_.load(std::memory_order_acquire);
    snap.lastConfirmedLtrFrame = lastConfirmedLtrFrame_.load(std::memory_order_acquire);
    snap.hasConfirmedLtrFrame = hasConfirmedLtrFrame_.load(std::memory_order_acquire);
    snap.cleanFrames = cleanFrames_.load(std::memory_order_relaxed);
    snap.fecRecoveredFrames = fecRecoveredFrames_.load(std::memory_order_relaxed);
    snap.unrecoverableFrames = unrecoverableFrames_.load(std::memory_order_relaxed);
    return snap;
}

bool GameStreamVideoSender::consumeIdrRequest() noexcept {
    return idrRequested_.exchange(false, std::memory_order_acq_rel);
}

bool GameStreamVideoSender::consumeRfiRequest(uint64_t& firstLostOut,
                                              uint64_t& lastLostOut) noexcept {
    if (!rfiRequested_.exchange(false, std::memory_order_acq_rel)) { return false; }
    firstLostOut = rfiFirstLost_.load(std::memory_order_relaxed);
    lastLostOut = rfiLastLost_.load(std::memory_order_relaxed);
    return true;
}

} // namespace satellite::gamestream
