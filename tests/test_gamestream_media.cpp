// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/byte_order.h"
#include "core/screen/gf256.h"
#include "gamestream/gs_audio_sender.h"
#include "gamestream/gs_rs_fec.h"
#include "gamestream/gs_video_sender.h"
#include "net/openssl_handles.h"
#include "test_util.h"

#include <openssl/evp.h>
#include <opus.h>
#include <opus_multistream.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

using namespace satellite::gamestream;

namespace {

// Thread-local allocation counter wired into global operator new to prove ZERO
// steady-state heap allocations on VideoSender and AudioSender hot paths.
thread_local bool g_countAllocs = false;
thread_local size_t g_allocCount = 0U;

struct NoAllocScope {
    NoAllocScope() noexcept {
        g_allocCount = 0U;
        g_countAllocs = true;
    }
    ~NoAllocScope() noexcept { g_countAllocs = false; }
    size_t count() const noexcept { return g_allocCount; }
};

void* gsAlloc(size_t size) noexcept {
    if (g_countAllocs) { ++g_allocCount; }
    return std::malloc(size == 0U ? 1U : size);
}

void* gsOrThrow(void* p) {
    if (p == nullptr) { throw std::bad_alloc(); }
    return p;
}

void (*volatile const gsFree)(void*) = std::free;

} // namespace

void* operator new(size_t sz) { return gsOrThrow(gsAlloc(sz)); }
void* operator new[](size_t sz) { return gsOrThrow(gsAlloc(sz)); }
void* operator new(size_t sz, const std::nothrow_t&) noexcept { return gsAlloc(sz); }
void* operator new[](size_t sz, const std::nothrow_t&) noexcept { return gsAlloc(sz); }
void operator delete(void* p) noexcept { gsFree(p); }
void operator delete[](void* p) noexcept { gsFree(p); }
void operator delete(void* p, size_t) noexcept { gsFree(p); }
void operator delete[](void* p, size_t) noexcept { gsFree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { gsFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { gsFree(p); }

namespace {

// Clean-room test verifier: GF(2^8) (0x11D, alpha=2) systematic Vandermonde RS erasure solver.
// Matches Moonlight / Sunshine / Apollo / Wolf clients (evaluation points x_0 = 0, x_r =
// alpha^(r-1)).
bool solveVandermondeErasures(size_t k, size_t total, size_t shardLen, const bool* present,
                              uint8_t* storage, size_t stride) {
    if (k == 0U || total < k || total > 255U) { return false; }
    const size_t m = total - k;
    std::vector<uint8_t> parityMat(m * k, 0U);
    if (m > 0U && !buildVandermondeParityMatrix(k, m, parityMat.data())) { return false; }

    std::vector<uint8_t> haveIdx;
    std::vector<const uint8_t*> havePtr;
    for (size_t i = 0U; i < total && haveIdx.size() < k; ++i) {
        if (present[i]) {
            haveIdx.push_back(static_cast<uint8_t>(i));
            havePtr.push_back(storage + (i * stride));
        }
    }
    if (haveIdx.size() < k) { return false; }

    std::vector<uint8_t> mat(k * k, 0U);
    std::vector<uint8_t> inv(k * k, 0U);
    for (size_t r = 0U; r < k; ++r) {
        inv[(r * k) + r] = 1U;
        const uint8_t idx = haveIdx[r];
        if (idx < k) {
            mat[(r * k) + idx] = 1U;
        } else {
            const size_t pRow = size_t{idx} - k;
            std::memcpy(mat.data() + (r * k), parityMat.data() + (pRow * k), k);
        }
    }

    for (size_t col = 0U; col < k; ++col) {
        size_t pivot = col;
        while (pivot < k && mat[(pivot * k) + col] == 0U) { ++pivot; }
        if (pivot == k) { return false; }
        if (pivot != col) {
            for (size_t j = 0U; j < k; ++j) {
                std::swap(mat[(col * k) + j], mat[(pivot * k) + j]);
                std::swap(inv[(col * k) + j], inv[(pivot * k) + j]);
            }
        }
        const uint8_t diagInv = satellite::screen::gfInverse(mat[(col * k) + col]);
        for (size_t j = 0U; j < k; ++j) {
            mat[(col * k) + j] = satellite::screen::gfMultiply(mat[(col * k) + j], diagInv);
            inv[(col * k) + j] = satellite::screen::gfMultiply(inv[(col * k) + j], diagInv);
        }
        for (size_t r = 0U; r < k; ++r) {
            if (r == col) { continue; }
            const uint8_t f = mat[(r * k) + col];
            if (f == 0U) { continue; }
            satellite::screen::gfMultiplyAddScalar(mat.data() + (r * k), mat.data() + (col * k), k,
                                                   f);
            satellite::screen::gfMultiplyAddScalar(inv.data() + (r * k), inv.data() + (col * k), k,
                                                   f);
        }
    }

    for (size_t d = 0U; d < k; ++d) {
        if (present[d]) { continue; }
        uint8_t* dst = storage + (d * stride);
        std::memset(dst, 0, shardLen);
        for (size_t c = 0U; c < k; ++c) {
            const uint8_t f = inv[(d * k) + c];
            if (f != 0U) { satellite::screen::gfMultiplyAddScalar(dst, havePtr[c], shardLen, f); }
        }
    }
    return true;
}

bool decryptVideoPayloadGcm(const std::array<uint8_t, 16>& key, uint32_t riKeyId, uint16_t rtpSeq,
                            const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
    if (srcLen <= VIDEO_GCM_TAG_BYTES) { return false; }
    satellite::net::OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new());
    std::array<uint8_t, 12> iv{};
    satellite::writeLE32(iv.data() + 0, static_cast<uint32_t>(rtpSeq));
    satellite::writeLE32(iv.data() + 4, riKeyId);
    iv[10] = static_cast<uint8_t>('V');

    const size_t ctLen = srcLen - VIDEO_GCM_TAG_BYTES;
    out.resize(ctLen);
    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1 ||
        EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key.data(), iv.data()) != 1) {
        return false;
    }
    int o1 = 0;
    int o2 = 0;
    std::array<uint8_t, 16> tag{};
    std::memcpy(tag.data(), src + ctLen, 16U);
    if (EVP_DecryptUpdate(ctx.get(), out.data(), &o1, src, static_cast<int>(ctLen)) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, 16, tag.data()) != 1 ||
        EVP_DecryptFinal_ex(ctx.get(), out.data() + o1, &o2) != 1) {
        return false;
    }
    out.resize(static_cast<size_t>(o1) + static_cast<size_t>(o2));
    return true;
}

bool decryptAudioPayloadCbc(const std::array<uint8_t, 16>& key, uint32_t riKeyId, uint16_t rtpSeq,
                            const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
    satellite::net::OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new());
    std::array<uint8_t, 16> iv{};
    satellite::writeBE32(iv.data(), riKeyId + static_cast<uint32_t>(rtpSeq));
    out.resize(srcLen);
    int o1 = 0;
    int o2 = 0;
    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_cbc(), nullptr, key.data(), iv.data()) != 1 ||
        EVP_DecryptUpdate(ctx.get(), out.data(), &o1, src, static_cast<int>(srcLen)) != 1 ||
        EVP_DecryptFinal_ex(ctx.get(), out.data() + o1, &o2) != 1) {
        return false;
    }
    out.resize(static_cast<size_t>(o1) + static_cast<size_t>(o2));
    return true;
}

struct CapturedPackets {
    struct Packet {
        std::array<uint8_t, 2048> buf{};
        size_t len = 0U;
        uint8_t operator[](size_t i) const noexcept { return buf[i]; }
        const uint8_t* data() const noexcept { return buf.data(); }
        size_t size() const noexcept { return len; }
    };
    struct List {
        std::vector<Packet> slots;
        size_t count = 0U;
        List() : slots(1024U) {}
        size_t size() const noexcept { return count; }
        const Packet& operator[](size_t i) const noexcept { return slots[i]; }
        const Packet* begin() const noexcept { return slots.data(); }
        const Packet* end() const noexcept { return slots.data() + count; }
    };
    List packets;
    static void sink(void* user, const uint8_t* data, size_t len) noexcept {
        auto* self = static_cast<CapturedPackets*>(user);
        if (self->packets.count >= self->packets.slots.size() || len > 2048U) { return; }
        auto& slot = self->packets.slots[self->packets.count++];
        if (len > 0U) { std::memcpy(slot.buf.data(), data, len); }
        slot.len = len;
    }
};

struct CountOnlySink {
    size_t packets = 0U;
    size_t bytes = 0U;
    static void sink(void* user, const uint8_t* /*data*/, size_t len) noexcept {
        auto* self = static_cast<CountOnlySink*>(user);
        ++self->packets;
        self->bytes += len;
    }
};

void verifyVideoRoundTripWithLoss(size_t frameSize, bool encrypted, size_t dropPerBlock) {
    VideoSenderConfig cfg;
    cfg.packetSize = 1392U;
    cfg.fecEnabled = true;
    cfg.baseFecPercent = 20U;
    cfg.minParityShards = 2U;
    cfg.encryptVideo = encrypted;
    for (size_t i = 0; i < 16U; ++i) { cfg.riKey[i] = static_cast<uint8_t>(0x30U + i); }
    cfg.riKeyId = 777U;

    GameStreamVideoSender sender;
    EXPECT(sender.configure(cfg));
    CapturedPackets cap;
    sender.setPacketSink(&CapturedPackets::sink, &cap);

    std::vector<uint8_t> frame(frameSize);
    for (size_t i = 0; i < frameSize; ++i) {
        frame[i] = static_cast<uint8_t>((i * 37U + 13U) & 0xFFU);
    }

    const size_t emitted = sender.sendFrame(42U, 90000U, frame.data(), frame.size(), true, 15U);
    EXPECT(emitted > 0U);
    EXPECT_EQ(cap.packets.size(), emitted);

    // Group shards by block and simulate dropping the first `dropPerBlock` data shards!
    struct BlockBuf {
        size_t dataShards = 0U;
        size_t totalShards = 0U;
        size_t shardLen = 0U;
        std::array<bool, VIDEO_MAX_SHARDS_PER_BLOCK> present{};
        std::array<size_t, VIDEO_MAX_SHARDS_PER_BLOCK> lengths{};
        std::vector<uint8_t> storage =
            std::vector<uint8_t>(VIDEO_MAX_SHARDS_PER_BLOCK * VIDEO_MAX_SHARD_PAYLOAD_BYTES, 0U);
    };
    std::array<BlockBuf, VIDEO_MAX_FEC_BLOCKS> blocks{};
    size_t blockCount = 1U;

    for (const auto& pkt : cap.packets) {
        EXPECT(pkt.size() > VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES);
        const uint16_t seq = satellite::readBE16(pkt.data() + 2);
        const uint8_t* innerPtr = pkt.data() + VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES;
        size_t innerLen = pkt.size() - (VIDEO_RTP_HEADER_BYTES + VIDEO_RESERVED_BYTES);
        std::vector<uint8_t> decrypted;
        if (encrypted) {
            EXPECT(
                decryptVideoPayloadGcm(cfg.riKey, cfg.riKeyId, seq, innerPtr, innerLen, decrypted));
            innerPtr = decrypted.data();
            innerLen = decrypted.size();
        }
        EXPECT(innerLen > NV_VIDEO_HEADER_BYTES);
        EXPECT_EQ(satellite::readLE32(innerPtr + 4), 42U);

        const unsigned multiBlocks = innerPtr[11];
        const size_t bIdx = (multiBlocks >> 4U) & 0x03U;
        blockCount = ((multiBlocks >> 6U) & 0x03U) + 1U;
        const uint32_t fecInfo = satellite::readLE32(innerPtr + 12);
        const size_t shardIdx = (fecInfo >> 12U) & 0x3FFU;
        const size_t dataShards = (fecInfo >> 22U) & 0x3FFU;
        const size_t payloadLen = innerLen - NV_VIDEO_HEADER_BYTES;

        auto& b = blocks[bIdx];
        b.dataShards = dataShards;
        b.totalShards = std::max(b.totalShards, shardIdx + 1U);
        b.shardLen = std::max(b.shardLen, payloadLen);

        // Simulate packet loss on data shards [0 .. dropPerBlock - 1] in every block!
        if (shardIdx < dropPerBlock) { continue; }

        uint8_t* dst = b.storage.data() + (shardIdx * VIDEO_MAX_SHARD_PAYLOAD_BYTES);
        std::memcpy(dst, innerPtr + NV_VIDEO_HEADER_BYTES, payloadLen);
        b.present[shardIdx] = true;
        b.lengths[shardIdx] = payloadLen;
    }

    std::vector<uint8_t> reconstructed;
    for (size_t bIdx = 0U; bIdx < blockCount; ++bIdx) {
        auto& b = blocks[bIdx];
        EXPECT(solveVandermondeErasures(b.dataShards, b.totalShards, b.shardLen, b.present.data(),
                                        b.storage.data(), VIDEO_MAX_SHARD_PAYLOAD_BYTES));
        for (size_t s = 0U; s < b.dataShards; ++s) {
            const uint8_t* src = b.storage.data() + (s * VIDEO_MAX_SHARD_PAYLOAD_BYTES);
            const size_t len = b.present[s] ? b.lengths[s] : b.shardLen;
            reconstructed.insert(reconstructed.end(), src, src + len);
        }
    }

    // Strip the 8-byte GameStream frame header and compare exact frame payload bytes!
    EXPECT(reconstructed.size() >= VIDEO_FRAME_HEADER_BYTES + frame.size());
    EXPECT(std::memcmp(reconstructed.data() + VIDEO_FRAME_HEADER_BYTES, frame.data(),
                       frame.size()) == 0);
}

void verifyAudioRoundTrip(uint32_t channels, bool encrypted) {
    AudioSenderConfig cfg;
    cfg.channels = channels;
    cfg.encryptAudio = encrypted;
    for (size_t i = 0; i < 16U; ++i) { cfg.riKey[i] = static_cast<uint8_t>(0x50U + i); }
    cfg.riKeyId = 1234U;

    GameStreamAudioSender sender;
    EXPECT(sender.configure(cfg));
    CapturedPackets cap;
    sender.setPacketSink(&CapturedPackets::sink, &cap);

    // Synthesize 4 x 5 ms sine-wave PCM frames (one complete RS(6,4) block).
    std::vector<float> pcm(AUDIO_FRAME_SAMPLES_5MS * channels, 0.0F);
    for (size_t blk = 0U; blk < AUDIO_FEC_DATA_SHARDS; ++blk) {
        for (size_t f = 0U; f < AUDIO_FRAME_SAMPLES_5MS; ++f) {
            const double t =
                static_cast<double>(blk * AUDIO_FRAME_SAMPLES_5MS + f) / AUDIO_SAMPLE_RATE_HZ;
            const auto sample = static_cast<float>(0.4 * std::sin(2.0 * 3.1415926535 * 440.0 * t));
            for (uint32_t c = 0U; c < channels; ++c) { pcm[(f * channels) + c] = sample; }
        }
        const size_t n = sender.sendPcm5ms(pcm.data(), pcm.size());
        EXPECT_EQ(n, blk == 3U ? size_t{3} : size_t{1});
    }
    EXPECT_EQ(cap.packets.size(), size_t{6}); // 4 data + 2 RS(6,4) parity

    // Simulate losing 2 of 4 data packets (shards 1 and 3) and recover via RS(6,4)!
    std::array<bool, AUDIO_FEC_TOTAL_SHARDS> present{};
    std::array<size_t, AUDIO_FEC_TOTAL_SHARDS> lengths{};
    std::array<uint8_t, AUDIO_FEC_TOTAL_SHARDS * AUDIO_MAX_WIRE_PAYLOAD> storage{};
    size_t maxLen = 0U;

    for (const auto& pkt : cap.packets) {
        const uint8_t pt = pkt[1] & 0x7FU;
        const uint16_t seq = satellite::readBE16(pkt.data() + 2);
        if (pt == AUDIO_RTP_PT_OPUS) {
            const size_t idx = seq % AUDIO_FEC_DATA_SHARDS;
            if (idx == 1U || idx == 3U) { continue; } // Drop 2 data packets!
            const size_t len = pkt.size() - AUDIO_RTP_HEADER_BYTES;
            std::memcpy(storage.data() + (idx * AUDIO_MAX_WIRE_PAYLOAD),
                        pkt.data() + AUDIO_RTP_HEADER_BYTES, len);
            present[idx] = true;
            lengths[idx] = len;
            maxLen = std::max(maxLen, len);
        } else {
            EXPECT_EQ(pt, AUDIO_RTP_PT_FEC);
            const uint8_t fecIdx = pkt[AUDIO_RTP_HEADER_BYTES + 0];
            const size_t slot = AUDIO_FEC_DATA_SHARDS + fecIdx;
            const size_t len = pkt.size() - AUDIO_RTP_HEADER_BYTES - AUDIO_FEC_HEADER_BYTES;
            std::memcpy(storage.data() + (slot * AUDIO_MAX_WIRE_PAYLOAD),
                        pkt.data() + AUDIO_RTP_HEADER_BYTES + AUDIO_FEC_HEADER_BYTES, len);
            present[slot] = true;
            lengths[slot] = len;
            maxLen = std::max(maxLen, len);
        }
    }

    EXPECT(solveVandermondeErasures(AUDIO_FEC_DATA_SHARDS, AUDIO_FEC_TOTAL_SHARDS, maxLen,
                                    present.data(), storage.data(), AUDIO_MAX_WIRE_PAYLOAD));

    // Verify recovered shards match the exact original wire bytes and decode with real libopus!
    OpusDecoder* stereoDec = nullptr;
    OpusMSDecoder* surroundDec = nullptr;
    int err = OPUS_OK;
    if (channels == 2U) {
        stereoDec = opus_decoder_create(48000, 2, &err);
        EXPECT(stereoDec != nullptr && err == OPUS_OK);
    } else if (channels == 6U) {
        const std::array<unsigned char, 6> map51 = {0, 4, 1, 2, 3, 5};
        surroundDec = opus_multistream_decoder_create(48000, 6, 4, 2, map51.data(), &err);
        EXPECT(surroundDec != nullptr && err == OPUS_OK);
    } else {
        const std::array<unsigned char, 8> map71 = {0, 6, 1, 2, 3, 4, 5, 7};
        surroundDec = opus_multistream_decoder_create(48000, 8, 5, 3, map71.data(), &err);
        EXPECT(surroundDec != nullptr && err == OPUS_OK);
    }

    std::vector<float> decoded(AUDIO_FRAME_SAMPLES_5MS * channels, 0.0F);
    for (size_t i = 0U; i < AUDIO_FEC_DATA_SHARDS; ++i) {
        const uint8_t* wire = storage.data() + (i * AUDIO_MAX_WIRE_PAYLOAD);
        // Verify exact match with original transmitted data packet (including dropped ones!).
        const auto& origPkt = cap.packets[i];
        const size_t origLen = origPkt.size() - AUDIO_RTP_HEADER_BYTES;
        EXPECT(std::memcmp(wire, origPkt.data() + AUDIO_RTP_HEADER_BYTES, origLen) == 0);

        const uint8_t* opusPtr = wire;
        size_t opusLen = origLen;
        std::vector<uint8_t> decrypted;
        if (encrypted) {
            EXPECT(decryptAudioPayloadCbc(cfg.riKey, cfg.riKeyId, static_cast<uint16_t>(i), wire,
                                          origLen, decrypted));
            opusPtr = decrypted.data();
            opusLen = decrypted.size();
        }
        const int frames =
            channels == 2U
                ? opus_decode_float(stereoDec, opusPtr, static_cast<opus_int32>(opusLen),
                                    decoded.data(), static_cast<int>(AUDIO_FRAME_SAMPLES_5MS), 0)
                : opus_multistream_decode_float(surroundDec, opusPtr,
                                                static_cast<opus_int32>(opusLen), decoded.data(),
                                                static_cast<int>(AUDIO_FRAME_SAMPLES_5MS), 0);
        EXPECT_EQ(frames, static_cast<int>(AUDIO_FRAME_SAMPLES_5MS));
    }

    if (stereoDec != nullptr) { opus_decoder_destroy(stereoDec); }
    if (surroundDec != nullptr) { opus_multistream_decoder_destroy(surroundDec); }
}

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_media", [] {
        {
            TEST("Systematic Vandermonde RS(n,k) over GF(2^8) 0x11D satisfies P * V_top == V_bot");
            // Verify AUDIO_RS_6_4_PARITY matches buildVandermondeParityMatrix(4, 2) exactly.
            std::array<uint8_t, 8> audioP{};
            EXPECT(buildVandermondeParityMatrix(4U, 2U, audioP.data()));
            for (size_t r = 0U; r < 2U; ++r) {
                for (size_t c = 0U; c < 4U; ++c) {
                    EXPECT_EQ(audioP[(r * 4U) + c], AUDIO_RS_6_4_PARITY[r][c]);
                }
            }
            // Verify algebraic identity P * V_top == V_bottom for representative video block shapes
            // using standard Moonlight/Rizzo evaluation points x_0 = 0, x_r = alpha^(r-1).
            for (const auto& [k, m] : std::array<std::pair<size_t, size_t>, 4>{
                     {{4U, 2U}, {11U, 3U}, {64U, 16U}, {200U, 50U}}}) {
                std::vector<uint8_t> pMat(m * k, 0U);
                EXPECT(buildVandermondeParityMatrix(k, m, pMat.data()));
                for (size_t p = 0U; p < m; ++p) {
                    const uint8_t xp = rsEvalPoint(k + p);
                    uint8_t xpPow = 1U;
                    for (size_t deg = 0U; deg < k; ++deg) {
                        uint8_t acc = 0U;
                        for (size_t c = 0U; c < k; ++c) {
                            const uint8_t xc = rsEvalPoint(c);
                            uint8_t xcPow = 1U;
                            for (size_t e = 0U; e < deg; ++e) {
                                xcPow = satellite::screen::gfMultiply(xcPow, xc);
                            }
                            acc ^= satellite::screen::gfMultiply(pMat[(p * k) + c], xcPow);
                        }
                        EXPECT_EQ(acc, xpPow);
                        xpPow = satellite::screen::gfMultiply(xpPow, xp);
                    }
                }
            }
        }

        {
            TEST("Video RTP + NV_VIDEO_PACKET + SIMD RS FEC single-block & multi-block recovery");
            // Single-block plaintext with 2 dropped data shards.
            verifyVideoRoundTripWithLoss(14000U, false, 2U);
            // Multi-block (3 blocks, ~400 KB) encrypted SS_ENC_VIDEO with 4 dropped data
            // shards/block!
            verifyVideoRoundTripWithLoss(400000U, true, 4U);
        }

        {
            TEST("Video live ABR & LTR feedback engine reacts to 0x5502, 0x0301, 0x0302");
            VideoSenderConfig cfg;
            cfg.minBitrateKbps = 5000U;
            cfg.maxBitrateKbps = 40000U;
            cfg.initialBitrateKbps = 20000U;
            cfg.baseFecPercent = 15U;

            GameStreamVideoSender sender;
            EXPECT(sender.configure(cfg));

            // 1) Heavy FEC recovery trims bitrate and raises FEC% while confirming LTR anchor.
            VideoFeedbackEvent fecRecover;
            fecRecover.kind = VideoFeedbackEvent::Kind::FrameFecStatus;
            fecRecover.frameIndex = 10U;
            fecRecover.totalDataShards = 20U;
            fecRecover.receivedDataShards = 18U;
            fecRecover.receivedParityShards = 2U;
            sender.onVideoFeedback(fecRecover);
            auto s1 = sender.abrSnapshot();
            EXPECT(s1.hasConfirmedLtrFrame);
            EXPECT_EQ(s1.lastConfirmedLtrFrame, 10U);
            EXPECT(s1.targetBitrateKbps < 20000U);
            EXPECT(s1.fecPercent > 15U);

            // 2) Clean streak of 15 frames advances LTR and ramps bitrate up / eases FEC down.
            const uint32_t bwAfterCut = s1.targetBitrateKbps;
            const uint8_t fecAfterBump = s1.fecPercent;
            for (uint32_t f = 11U; f < 26U; ++f) {
                VideoFeedbackEvent clean;
                clean.kind = VideoFeedbackEvent::Kind::FrameFecStatus;
                clean.frameIndex = f;
                clean.totalDataShards = 20U;
                clean.receivedDataShards = 20U;
                clean.receivedParityShards = 0U;
                sender.onVideoFeedback(clean);
            }
            auto s2 = sender.abrSnapshot();
            EXPECT_EQ(s2.lastConfirmedLtrFrame, 25U);
            EXPECT(s2.targetBitrateKbps > bwAfterCut);
            EXPECT(s2.fecPercent < fecAfterBump);

            // 3) RFI (0x0301) and IDR (0x0302) requests latch atomically and cut bitrate.
            VideoFeedbackEvent rfi;
            rfi.kind = VideoFeedbackEvent::Kind::InvalidateRefFrames;
            rfi.firstLostFrame = 26U;
            rfi.lastLostFrame = 28U;
            sender.onVideoFeedback(rfi);
            uint64_t f1 = 0U;
            uint64_t f2 = 0U;
            EXPECT(sender.consumeRfiRequest(f1, f2));
            EXPECT_EQ(f1, 26U);
            EXPECT_EQ(f2, 28U);
            EXPECT(!sender.consumeRfiRequest(f1, f2));

            VideoFeedbackEvent idr;
            idr.kind = VideoFeedbackEvent::Kind::RequestIdr;
            sender.onVideoFeedback(idr);
            EXPECT(sender.consumeIdrRequest());
            EXPECT(!sender.consumeIdrRequest());
        }

        {
            TEST("Audio 5ms 48kHz Opus (2.0 / 5.1 / 7.1) + RS(6,4) recovery + AES-128-CBC");
            verifyAudioRoundTrip(2U, false);
            verifyAudioRoundTrip(2U, true);
            verifyAudioRoundTrip(6U, true);
            verifyAudioRoundTrip(8U, true);
        }

        {
            TEST("ZERO heap allocations on VideoSender and AudioSender media hot paths");
            VideoSenderConfig vcfg;
            vcfg.encryptVideo = true;
            for (size_t i = 0; i < 16U; ++i) { vcfg.riKey[i] = static_cast<uint8_t>(i + 1U); }
            GameStreamVideoSender video;
            EXPECT(video.configure(vcfg));
            CountOnlySink videoSink;
            video.setPacketSink(&CountOnlySink::sink, &videoSink);

            AudioSenderConfig acfg;
            acfg.channels = 6U;
            acfg.encryptAudio = true;
            acfg.riKey = vcfg.riKey;
            GameStreamAudioSender audio;
            EXPECT(audio.configure(acfg));
            CountOnlySink audioSink;
            audio.setPacketSink(&CountOnlySink::sink, &audioSink);

            std::vector<uint8_t> bigFrame(320000U, 0xABU);
            std::vector<uint8_t> smallFrame(18000U, 0x5CU);
            std::vector<float> pcm51(AUDIO_FRAME_SAMPLES_5MS * 6U, 0.1F);

            // Warm up once, then prove strictly ZERO allocations across steady-state frames
            // including dynamic frame size / RS matrix recomputation and encrypted 5.1 audio.
            EXPECT(video.sendFrame(1U, 1000U, bigFrame.data(), bigFrame.size(), true) > 0U);
            EXPECT(audio.sendPcm5ms(pcm51.data(), pcm51.size()) > 0U);

            size_t hotPathAllocs = 0U;
            {
                NoAllocScope guard;
                for (uint32_t i = 2U; i < 20U; ++i) {
                    const auto& f = (i % 2U == 0U) ? bigFrame : smallFrame;
                    const size_t vp = video.sendFrame(i, i * 1500U, f.data(), f.size(), false);
                    EXPECT(vp > 0U);
                    VideoFeedbackEvent fb;
                    fb.kind = VideoFeedbackEvent::Kind::FrameFecStatus;
                    fb.frameIndex = i;
                    fb.totalDataShards = 10U;
                    fb.receivedDataShards = 10U;
                    video.onVideoFeedback(fb);
                }
                for (int i = 0; i < 40; ++i) {
                    const size_t ap = audio.sendPcm5ms(pcm51.data(), pcm51.size());
                    EXPECT(ap > 0U);
                }
                hotPathAllocs = guard.count();
            }
            EXPECT_EQ(hotPathAllocs, size_t{0});
            EXPECT(videoSink.packets > 100U);
            EXPECT(audioSink.packets > 40U);
        }
    });
}
