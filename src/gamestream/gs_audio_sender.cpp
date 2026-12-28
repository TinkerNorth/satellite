// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_audio_sender.h"

#include "core/byte_order.h"
#include "core/screen/gf256.h"
#include "gamestream/gs_rs_fec.h"
#include "net/net_compat.h"

#include <openssl/evp.h>
#include <opus.h>
#include <opus_multistream.h>
#include <sodium.h>

#include <algorithm>
#include <cstring>
#include <thread>

namespace satellite::gamestream {
namespace {

uint32_t defaultBitrateForChannels(uint32_t channels) noexcept {
    if (channels == 8U) { return 320000U; }
    if (channels == 6U) { return 256000U; }
    return 128000U;
}

// RFC 7845 Mapping Family 1 for Vorbis/Opus surround channel layouts.
// 5.1 Vorbis [FL, FC, FR, RL, RR, LFE]: 4 streams (2 coupled: FL/FR, RL/RR; 2 mono: FC, LFE)
constexpr std::array<unsigned char, 6> MAP_51 = {0, 4, 1, 2, 3, 5};
// 7.1 Vorbis [FL, FC, FR, SL, SR, RL, RR, LFE]: 5 streams (3 coupled + 2 mono)
constexpr std::array<unsigned char, 8> MAP_71 = {0, 6, 1, 2, 3, 4, 5, 7};

} // namespace

struct GameStreamAudioSender::CodecCryptoImpl {
    OpusEncoder* stereoEncoder = nullptr;
    OpusMSEncoder* surroundEncoder = nullptr;
    EVP_CIPHER_CTX* cbcCtx = nullptr;
    std::array<uint8_t, 16> key{};
    uint32_t riKeyId = 0U;
    bool keyReady = false;

    CodecCryptoImpl() : cbcCtx(EVP_CIPHER_CTX_new()) {}

    ~CodecCryptoImpl() {
        destroyEncoders();
        if (cbcCtx != nullptr) { EVP_CIPHER_CTX_free(cbcCtx); }
    }

    void destroyEncoders() noexcept {
        if (stereoEncoder != nullptr) {
            opus_encoder_destroy(stereoEncoder);
            stereoEncoder = nullptr;
        }
        if (surroundEncoder != nullptr) {
            opus_multistream_encoder_destroy(surroundEncoder);
            surroundEncoder = nullptr;
        }
    }

    bool initEncoder(uint32_t channels, uint32_t bitrateBps) noexcept {
        destroyEncoders();
        int err = OPUS_OK;
        const int bitrate = static_cast<int>(bitrateBps);

        if (channels == 2U) {
            stereoEncoder = opus_encoder_create(static_cast<opus_int32>(AUDIO_SAMPLE_RATE_HZ), 2,
                                                OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
            if (stereoEncoder == nullptr || err != OPUS_OK) {
                destroyEncoders();
                return false;
            }
            if (opus_encoder_ctl(stereoEncoder, OPUS_SET_BITRATE(bitrate)) != OPUS_OK ||
                opus_encoder_ctl(stereoEncoder, OPUS_SET_VBR(0)) != OPUS_OK ||
                opus_encoder_ctl(stereoEncoder, OPUS_SET_COMPLEXITY(5)) != OPUS_OK) {
                destroyEncoders();
                return false;
            }
            return true;
        }

        if (channels == 6U) {
            surroundEncoder = opus_multistream_encoder_create(
                static_cast<opus_int32>(AUDIO_SAMPLE_RATE_HZ), 6, 4, 2, MAP_51.data(),
                OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
        } else if (channels == 8U) {
            surroundEncoder = opus_multistream_encoder_create(
                static_cast<opus_int32>(AUDIO_SAMPLE_RATE_HZ), 8, 5, 3, MAP_71.data(),
                OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
        } else {
            return false;
        }

        if (surroundEncoder == nullptr || err != OPUS_OK) {
            destroyEncoders();
            return false;
        }
        if (opus_multistream_encoder_ctl(surroundEncoder, OPUS_SET_BITRATE(bitrate)) != OPUS_OK ||
            opus_multistream_encoder_ctl(surroundEncoder, OPUS_SET_VBR(0)) != OPUS_OK ||
            opus_multistream_encoder_ctl(surroundEncoder, OPUS_SET_COMPLEXITY(5)) != OPUS_OK) {
            destroyEncoders();
            return false;
        }
        return true;
    }

    bool bindKey(const std::array<uint8_t, 16>& k, uint32_t id) noexcept {
        key = k;
        riKeyId = id;
        keyReady = false;
        if (cbcCtx == nullptr) { return false; }
        // Bind AES-128-CBC cipher and key schedule ONCE so hot-path encryption
        // only supplies the 16-byte IV with zero OpenSSL 3 heap allocations.
        if (EVP_EncryptInit_ex(cbcCtx, EVP_aes_128_cbc(), nullptr, key.data(), nullptr) != 1) {
            return false;
        }
        keyReady = true;
        return true;
    }
};

GameStreamAudioSender::GameStreamAudioSender() : impl_(std::make_unique<CodecCryptoImpl>()) {
    static const bool sodiumReady = (sodium_init() >= 0);
    (void)sodiumReady;
    gfMulAdd_ = screen::fastestGfKernel().multiplyAdd;
}

GameStreamAudioSender::~GameStreamAudioSender() { closeUdpSocket(); }

bool GameStreamAudioSender::configure(const AudioSenderConfig& config) {
    if (config.channels != 2U && config.channels != 6U && config.channels != 8U) { return false; }
    config_ = config;
    if (config_.bitrateBps == 0U) {
        config_.bitrateBps = defaultBitrateForChannels(config.channels);
    }

    expectedPing_.fill(0);
    expectedPingLen_ = std::min<size_t>(config.pingPayload.size(), expectedPing_.size());
    if (expectedPingLen_ > 0U) {
        std::memcpy(expectedPing_.data(), config.pingPayload.data(), expectedPingLen_);
    }

    rtpSeq_ = 0U;
    rtpTimestamp_ = 0U;
    blockBaseSeq_ = 0U;
    blockBaseTimestamp_ = 0U;
    blockIndex_ = 0U;
    blockMaxPayloadLen_ = 0U;

    if (!impl_->initEncoder(config_.channels, config_.bitrateBps)) { return false; }
    if (config_.encryptAudio && !impl_->bindKey(config_.riKey, config_.riKeyId)) { return false; }
    return true;
}

bool GameStreamAudioSender::openUdpSocket(const std::string& bindHost, uint16_t port) {
    closeUdpSocket();
    netInit();
    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) { return false; }
    netDisableUdpConnReset(sock);
    netSetNonBlocking(sock, true);

    // Tune UDP socket for 5 ms real-time audio: 256 KB send buffer + DSCP EF voice class.
    const int sndBuf = 256 * 1024;
    (void)::setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf),
                       sizeof(sndBuf));
#ifndef _WIN32
    const int tosAudio = 0xB8; // DSCP EF (46) << 2
    (void)::setsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tosAudio),
                       sizeof(tosAudio));
#endif
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE) && defined(NET_SERVICE_TYPE_VO)
    const int svcType = NET_SERVICE_TYPE_VO;
    (void)::setsockopt(sock, SOL_SOCKET, SO_NET_SERVICE_TYPE,
                       reinterpret_cast<const char*>(&svcType), sizeof(svcType));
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

void GameStreamAudioSender::closeUdpSocket() {
    const auto fd = udpSock_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) { closesocket(static_cast<SOCKET>(fd)); }
    boundPort_.store(0U, std::memory_order_release);
    hasPeer_.store(false, std::memory_order_release);
}

bool GameStreamAudioSender::acceptPingPayload(const uint8_t* data, size_t len) const noexcept {
    if (data == nullptr) { return false; }
    if (len == 4U && std::memcmp(data, "PING", 4U) == 0) { return true; }
    if (len >= 20U && expectedPingLen_ > 0U) {
        return std::memcmp(data, expectedPing_.data(), expectedPingLen_) == 0;
    }
    return false;
}

bool GameStreamAudioSender::pollClientPing() noexcept {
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

bool GameStreamAudioSender::encryptAudioCbc(uint16_t rtpSeq, const uint8_t* plain, size_t plainLen,
                                            uint8_t* out, size_t outCap, size_t& outLen) noexcept {
    if (!impl_->keyReady || impl_->cbcCtx == nullptr || plainLen + 16U > outCap) { return false; }
    std::array<uint8_t, 16> iv{};
    writeBE32(iv.data(), impl_->riKeyId + static_cast<uint32_t>(rtpSeq));

    if (EVP_EncryptInit_ex(impl_->cbcCtx, nullptr, nullptr, nullptr, iv.data()) != 1) {
        return false;
    }
    int out1 = 0;
    if (EVP_EncryptUpdate(impl_->cbcCtx, out, &out1, plain, static_cast<int>(plainLen)) != 1) {
        return false;
    }
    int out2 = 0;
    if (EVP_EncryptFinal_ex(impl_->cbcCtx, out + out1, &out2) != 1) { return false; }
    outLen = static_cast<size_t>(out1) + static_cast<size_t>(out2);
    return outLen > 0U && outLen <= outCap;
}

void GameStreamAudioSender::setPacketSink(RawPacketSinkFn sink, void* user) noexcept {
    sinkFn_.store(nullptr, std::memory_order_seq_cst);
    while (sinkInFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
    sinkUser_.store(user, std::memory_order_relaxed);
    if (sink != nullptr) { sinkFn_.store(sink, std::memory_order_seq_cst); }
}

void GameStreamAudioSender::emitPacket(const uint8_t* data, size_t len) noexcept {
    if (sinkFn_.load(std::memory_order_acquire) != nullptr) {
        sinkInFlight_.fetch_add(1U, std::memory_order_seq_cst);
        if (const RawPacketSinkFn fn = sinkFn_.load(std::memory_order_seq_cst); fn != nullptr) {
            fn(sinkUser_.load(std::memory_order_relaxed), data, len);
        }
        sinkInFlight_.fetch_sub(1U, std::memory_order_seq_cst);
    }
    const auto fd = udpSock_.load(std::memory_order_acquire);
    if (fd >= 0 && hasPeer_.load(std::memory_order_acquire)) {
        ::sendto(static_cast<SOCKET>(fd), reinterpret_cast<const char*>(data),
                 static_cast<int>(len), 0,
                 reinterpret_cast<const sockaddr*>(peerAddrStorage_.data()),
                 static_cast<socklen_t>(peerAddrLen_));
    }
}

size_t GameStreamAudioSender::emitFecParityPair() noexcept {
    const size_t shardLen = blockMaxPayloadLen_;
    if (shardLen == 0U || shardLen > AUDIO_MAX_WIRE_PAYLOAD) { return 0U; }

    size_t sent = 0U;
    for (size_t p = 0U; p < AUDIO_FEC_PARITY_SHARDS; ++p) {
        uint8_t* parityDst = fecSlab_[AUDIO_FEC_DATA_SHARDS + p].data();
        std::memset(parityDst, 0, shardLen);
        for (size_t s = 0U; s < AUDIO_FEC_DATA_SHARDS; ++s) {
            const uint8_t coeff = AUDIO_RS_6_4_PARITY[p][s];
            if (coeff == 0U) { continue; }
            gfMulAdd_(parityDst, fecSlab_[s].data(), shardLen, coeff);
        }

        // 12B RTP header (PT=127) + 12B Audio FEC header + parity payload.
        const auto fecSeq = static_cast<uint16_t>(blockBaseSeq_ + AUDIO_FEC_DATA_SHARDS + p);
        txBuf_[0] = 0x80U;
        txBuf_[1] = AUDIO_RTP_PT_FEC;
        writeBE16(txBuf_.data() + 2, fecSeq);
        writeBE32(txBuf_.data() + 4, blockBaseTimestamp_);
        writeBE32(txBuf_.data() + 8, config_.ssrc);

        uint8_t* fecHdr = txBuf_.data() + AUDIO_RTP_HEADER_BYTES;
        fecHdr[0] = static_cast<uint8_t>(p);
        fecHdr[1] = AUDIO_RTP_PT_OPUS;
        writeBE16(fecHdr + 2, blockBaseSeq_);
        writeBE32(fecHdr + 4, blockBaseTimestamp_);
        writeBE32(fecHdr + 8, config_.ssrc);

        std::memcpy(fecHdr + AUDIO_FEC_HEADER_BYTES, parityDst, shardLen);
        emitPacket(txBuf_.data(), AUDIO_RTP_HEADER_BYTES + AUDIO_FEC_HEADER_BYTES + shardLen);
        ++sent;
    }
    return sent;
}

size_t GameStreamAudioSender::sendOpusFrame(const uint8_t* opusData, size_t opusLen) noexcept {
    if (opusData == nullptr || opusLen == 0U || opusLen + 16U > AUDIO_MAX_WIRE_PAYLOAD) {
        return 0U;
    }

    const uint16_t seq = rtpSeq_++;
    const uint32_t ts = rtpTimestamp_;
    rtpTimestamp_ += static_cast<uint32_t>(AUDIO_FRAME_SAMPLES_5MS);

    if (blockIndex_ == 0U) {
        blockBaseSeq_ = seq;
        blockBaseTimestamp_ = ts;
        blockMaxPayloadLen_ = 0U;
    }

    // Write 12B RTP data header.
    txBuf_[0] = 0x80U;
    txBuf_[1] = AUDIO_RTP_PT_OPUS;
    writeBE16(txBuf_.data() + 2, seq);
    writeBE32(txBuf_.data() + 4, ts);
    writeBE32(txBuf_.data() + 8, config_.ssrc);

    uint8_t* wirePayload = txBuf_.data() + AUDIO_RTP_HEADER_BYTES;
    size_t wireLen = opusLen;
    if (config_.encryptAudio) {
        if (!encryptAudioCbc(seq, opusData, opusLen, wirePayload, AUDIO_MAX_WIRE_PAYLOAD,
                             wireLen)) {
            return 0U;
        }
    } else {
        std::memcpy(wirePayload, opusData, opusLen);
    }

    // Save into RS(6,4) data shard slab (zero-padded for uniform parity length).
    std::memcpy(fecSlab_[blockIndex_].data(), wirePayload, wireLen);
    if (wireLen < AUDIO_MAX_WIRE_PAYLOAD) {
        std::memset(fecSlab_[blockIndex_].data() + wireLen, 0, AUDIO_MAX_WIRE_PAYLOAD - wireLen);
    }
    blockMaxPayloadLen_ = std::max<uint16_t>(blockMaxPayloadLen_, static_cast<uint16_t>(wireLen));

    emitPacket(txBuf_.data(), AUDIO_RTP_HEADER_BYTES + wireLen);
    size_t packets = 1U;

    ++blockIndex_;
    if (blockIndex_ == AUDIO_FEC_DATA_SHARDS) {
        packets += emitFecParityPair();
        blockIndex_ = 0U;
        blockMaxPayloadLen_ = 0U;
    }
    return packets;
}

size_t GameStreamAudioSender::sendPcm5ms(const float* interleavedPcm,
                                         size_t totalSamples) noexcept {
    const size_t expectedSamples = AUDIO_FRAME_SAMPLES_5MS * size_t{config_.channels};
    if (interleavedPcm == nullptr || totalSamples < expectedSamples) { return 0U; }

    int encodedBytes = -1;
    if (config_.channels == 2U && impl_->stereoEncoder != nullptr) {
        encodedBytes = opus_encode_float(
            impl_->stereoEncoder, interleavedPcm, static_cast<int>(AUDIO_FRAME_SAMPLES_5MS),
            opusScratch_.data(), static_cast<opus_int32>(AUDIO_MAX_WIRE_PAYLOAD - 16U));
    } else if (impl_->surroundEncoder != nullptr) {
        encodedBytes = opus_multistream_encode_float(
            impl_->surroundEncoder, interleavedPcm, static_cast<int>(AUDIO_FRAME_SAMPLES_5MS),
            opusScratch_.data(), static_cast<opus_int32>(AUDIO_MAX_WIRE_PAYLOAD - 16U));
    }
    if (encodedBytes <= 0) { return 0U; }
    return sendOpusFrame(opusScratch_.data(), static_cast<size_t>(encodedBytes));
}

} // namespace satellite::gamestream
