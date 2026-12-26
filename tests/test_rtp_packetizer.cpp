// SPDX-License-Identifier: LGPL-3.0-or-later
// RTP header / RFC 8285 extensions, H.264 mode-1 single-NALU & FU-A packetizer,
// and Opus RFC 7587 packetizer tests.
#include "core/bits.h"
#include "core/cast/rtp_packetizer.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <vector>

using namespace satellite::cast;

namespace {

struct CapturedPacket {
    std::array<uint8_t, RTP_MAX_PACKET_BYTES> data{};
    size_t size = 0;
    uint16_t rtpSeq = 0;
    uint16_t twccSeq = 0;
    size_t twccOffset = 0;
    bool marker = false;

    std::span<const uint8_t> bytes() const noexcept { return {data.data(), size}; }
};

struct CaptureList {
    std::array<CapturedPacket, 32> items{};
    size_t count = 0;
    void clear() noexcept { count = 0; }
};

void captureEmit(void* ctx, const EmittedRtpPacket& packet) noexcept {
    auto* list = static_cast<CaptureList*>(ctx);
    if (list->count >= list->items.size() || packet.bytes.size() > RTP_MAX_PACKET_BYTES) return;
    CapturedPacket& dst = list->items[list->count++];
    std::copy(packet.bytes.begin(), packet.bytes.end(), dst.data.begin());
    dst.size = packet.bytes.size();
    dst.rtpSeq = packet.rtpSeq;
    dst.twccSeq = packet.twccSeq;
    dst.twccOffset = packet.twccOffset;
    dst.marker = packet.marker;
}

size_t rtpHeaderBytes(std::span<const uint8_t> pkt) {
    EXPECT(pkt.size() >= RTP_FIXED_HEADER_BYTES);
    const size_t csrcBytes = (static_cast<size_t>(pkt[0]) & 0x0FU) * 4U;
    size_t pos = RTP_FIXED_HEADER_BYTES + csrcBytes;
    if ((pkt[0] & 0x10U) != 0U) {
        EXPECT(pkt.size() >= pos + 4);
        const uint16_t words = satellite::bits::loadBe16(pkt.data() + pos + 2);
        pos += 4U + static_cast<size_t>(words) * 4U;
    }
    EXPECT(pos <= pkt.size());
    return pos;
}

void testRtpHeaderAndExtensions() {
    TEST("rtp_header_and_rfc8285_extensions");
    RtpHeaderConfig cfg;
    cfg.payloadType = 96;
    cfg.marker = true;
    cfg.seq = 0x1234;
    cfg.timestamp = 0x90ABCDEFU;
    cfg.ssrc = 0xCAFEBABEU;
    cfg.twccExtId = 5;
    cfg.twccSeq = 0x0042;
    cfg.playoutDelayExtId = 6;
    cfg.includePlayoutDelay = true;
    cfg.playoutMin10ms = 0;
    cfg.playoutMax10ms = 0;
    cfg.midExtId = 3;
    cfg.mid = "0";

    std::array<uint8_t, 64> out{};
    size_t twccOffset = 0;
    const size_t len = writeRtpHeader(cfg, out, &twccOffset);
    // 12 fixed + 4 ext header + 3 (TWCC) + 4 (playout) + 2 (MID) = 9 body -> 12 aligned -> 28
    // total.
    EXPECT_EQ(len, size_t{28});
    EXPECT_EQ(out[0], uint8_t{0x90}); // V=2, X=1
    EXPECT_EQ(out[1], uint8_t{0x80U | 96U});
    EXPECT_EQ(satellite::bits::loadBe16(out.data() + 2), uint16_t{0x1234});
    EXPECT_EQ(satellite::bits::loadBe32(out.data() + 4), uint32_t{0x90ABCDEFU});
    EXPECT_EQ(satellite::bits::loadBe32(out.data() + 8), uint32_t{0xCAFEBABEU});
    EXPECT_EQ(satellite::bits::loadBe16(out.data() + 12), uint16_t{0xBEDE});
    EXPECT_EQ(satellite::bits::loadBe16(out.data() + 14), uint16_t{3});
    EXPECT_EQ(twccOffset, size_t{17});
    EXPECT_EQ(satellite::bits::loadBe16(out.data() + twccOffset), uint16_t{0x0042});
    // Playout delay: id=6, L=2 (3 bytes), min=0, max=0.
    EXPECT_EQ(out[19], uint8_t{(6U << 4U) | 2U});
    EXPECT_EQ(out[20], uint8_t{0});
    EXPECT_EQ(out[21], uint8_t{0});
    EXPECT_EQ(out[22], uint8_t{0});
    // MID: id=3, L=0 (1 byte), "0".
    EXPECT_EQ(out[23], uint8_t{(3U << 4U) | 0U});
    EXPECT_EQ(out[24], static_cast<uint8_t>('0'));
    // Zero padding to 32-bit boundary.
    EXPECT_EQ(out[25], uint8_t{0});
    EXPECT_EQ(out[26], uint8_t{0});
    EXPECT_EQ(out[27], uint8_t{0});

    // Too-small buffer fails cleanly without writing past bounds.
    EXPECT_EQ(writeRtpHeader(cfg, std::span(out).first(10), &twccOffset), size_t{0});
    EXPECT_EQ(twccOffset, size_t{0});
}

void testH264SingleNalAndCachedSpsPps() {
    TEST("h264_single_nal_and_sps_pps_prepend");
    H264RtpPacketizer::Config cfg;
    cfg.payloadType = 96;
    cfg.ssrc = 0x11223344U;
    cfg.extensions = {.twcc = 5, .playoutDelay = 6, .mid = 3};
    cfg.mid = "0";
    cfg.startSeq = 100;
    cfg.startTimestamp = 1000;
    H264RtpPacketizer pkt(cfg);

    // First keyframe carries AUD (skipped), SPS, PPS, and small IDR.
    const std::vector<uint8_t> frame1 = {
        0, 0, 0, 1,    0x09, 0x10,                         // AUD (should be stripped)
        0, 0, 0, 1,    0x67, 0x42, 0xE0, 0x1F,             // SPS
        0, 0, 1, 0x68, 0xCE, 0x38, 0x80,                   // PPS (3-byte start code)
        0, 0, 0, 1,    0x65, 0x88, 0x84, 0x21, 0xAA, 0xBB, // IDR
    };

    CaptureList out;
    std::array<uint8_t, RTP_MAX_PACKET_BYTES> scratch{};
    uint16_t twcc = 1;
    const uint32_t count = pkt.packetize(frame1, 1'000'000, twcc, scratch, captureEmit, &out);
    EXPECT_EQ(count, uint32_t{3});
    EXPECT_EQ(out.count, size_t{3});
    EXPECT_EQ(twcc, uint16_t{4});

    // Only the last packet of the access unit carries the marker bit.
    EXPECT(!out.items[0].marker);
    EXPECT(!out.items[1].marker);
    EXPECT(out.items[2].marker);
    EXPECT_EQ(out.items[0].rtpSeq, uint16_t{100});
    EXPECT_EQ(out.items[1].rtpSeq, uint16_t{101});
    EXPECT_EQ(out.items[2].rtpSeq, uint16_t{102});

    // All three packets share the 90 kHz timestamp (1000 + 90000 = 91000).
    for (size_t i = 0; i < out.count; ++i) {
        const auto& p = out.items[i];
        EXPECT_EQ(satellite::bits::loadBe32(p.data.data() + 4), uint32_t{91'000});
        EXPECT(p.twccOffset > 0);
        EXPECT_EQ(satellite::bits::loadBe16(p.data.data() + p.twccOffset), p.twccSeq);
    }
    EXPECT_EQ(out.items[0].data[rtpHeaderBytes(out.items[0].bytes())], uint8_t{0x67});
    EXPECT_EQ(out.items[1].data[rtpHeaderBytes(out.items[1].bytes())], uint8_t{0x68});
    EXPECT_EQ(out.items[2].data[rtpHeaderBytes(out.items[2].bytes())], uint8_t{0x65});

    // Second IDR omits SPS/PPS: packetizer must prepend the cached SPS and PPS automatically.
    const std::vector<uint8_t> bareIdr = {0, 0, 0, 1, 0x65, 0x99, 0x88, 0x77};
    out.clear();
    const uint32_t count2 = pkt.packetize(bareIdr, 1'016'667, twcc, scratch, captureEmit, &out);
    EXPECT_EQ(count2, uint32_t{3});
    EXPECT_EQ(out.items[0].data[rtpHeaderBytes(out.items[0].bytes())], uint8_t{0x67});
    EXPECT_EQ(out.items[1].data[rtpHeaderBytes(out.items[1].bytes())], uint8_t{0x68});
    EXPECT_EQ(out.items[2].data[rtpHeaderBytes(out.items[2].bytes())], uint8_t{0x65});
    EXPECT(!out.items[0].marker);
    EXPECT(!out.items[1].marker);
    EXPECT(out.items[2].marker);
}

void testH264FuaFragmentationAndReassembly() {
    TEST("h264_fua_fragmentation_and_reassembly");
    H264RtpPacketizer::Config cfg;
    cfg.payloadType = 96;
    cfg.ssrc = 0x55667788U;
    cfg.extensions = {.twcc = 5, .playoutDelay = 6, .mid = 3};
    cfg.mid = "0";
    cfg.maxPacketBytes = 320;
    cfg.startSeq = 65534; // verify 16-bit sequence rollover
    H264RtpPacketizer pkt(cfg);

    // Build a large non-IDR slice (NAL header 0x41: NRI=2, type=1) exceeding 320 bytes.
    std::vector<uint8_t> originalNal(1000);
    originalNal[0] = 0x41;
    for (size_t i = 1; i < originalNal.size(); ++i) {
        originalNal[i] = static_cast<uint8_t>((i * 37U + 13U) & 0xFFU);
    }
    std::vector<uint8_t> annexB = {0, 0, 0, 1};
    annexB.insert(annexB.end(), originalNal.begin(), originalNal.end());

    CaptureList out;
    std::array<uint8_t, RTP_MAX_PACKET_BYTES> scratch{};
    uint16_t twcc = 65535;
    const uint32_t count = pkt.packetize(annexB, 500'000, twcc, scratch, captureEmit, &out);
    EXPECT(count >= 4U);
    EXPECT_EQ(out.count, static_cast<size_t>(count));

    // Reassemble FU-A fragments and verify byte-exact equality with originalNal.
    std::vector<uint8_t> reassembled;
    for (size_t i = 0; i < out.count; ++i) {
        const auto& item = out.items[i];
        EXPECT(item.size <= cfg.maxPacketBytes);
        const size_t hLen = rtpHeaderBytes(item.bytes());
        EXPECT(item.size > hLen + 2);
        const uint8_t fuInd = item.data[hLen];
        const uint8_t fuHdr = item.data[hLen + 1];
        EXPECT_EQ(fuInd, uint8_t{0x40U | 28U}); // preserves NRI=2, F=0, FU-A type=28
        const bool startBit = (fuHdr & 0x80U) != 0U;
        const bool endBit = (fuHdr & 0x40U) != 0U;
        EXPECT_EQ(startBit, i == 0);
        EXPECT_EQ(endBit, i + 1 == out.count);
        EXPECT_EQ(item.marker, i + 1 == out.count);
        EXPECT_EQ(fuHdr & 0x1FU, uint8_t{1});
        if (startBit) {
            reassembled.push_back(static_cast<uint8_t>((fuInd & 0xE0U) | (fuHdr & 0x1FU)));
        }
        const auto frag = item.bytes().subspan(hLen + 2);
        reassembled.insert(reassembled.end(), frag.begin(), frag.end());
    }
    EXPECT(reassembled == originalNal);
    // Sequence rolled over cleanly: 65534, 65535, 0, 1...
    EXPECT_EQ(out.items[0].rtpSeq, uint16_t{65534});
    EXPECT_EQ(out.items[1].rtpSeq, uint16_t{65535});
    EXPECT_EQ(out.items[2].rtpSeq, uint16_t{0});
    EXPECT_EQ(out.items[0].twccSeq, uint16_t{65535});
    EXPECT_EQ(out.items[1].twccSeq, uint16_t{0});
}

void testOpusRtpPacketizer() {
    TEST("opus_rtp_packetizer_48khz_and_talkspurt");
    OpusRtpPacketizer::Config cfg;
    cfg.payloadType = 111;
    cfg.ssrc = 0xAABBCCDDU;
    cfg.extensions = {.twcc = 5, .playoutDelay = 0, .mid = 3};
    cfg.mid = "1";
    cfg.ptimeMs = 20;
    cfg.startSeq = 500;
    cfg.startTimestamp = 10'000;
    OpusRtpPacketizer opus(cfg);

    const std::array<uint8_t, 6> frame = {0xF8, 0xFF, 0xFE, 0x01, 0x02, 0x03};
    std::array<uint8_t, 128> pkt1{};
    std::array<uint8_t, 128> pkt2{};
    uint16_t twcc = 10;
    uint16_t rtpSeq = 0;

    const size_t n1 = opus.packetize(frame, 1'000'000, true, twcc, pkt1, &rtpSeq);
    EXPECT(n1 > RTP_FIXED_HEADER_BYTES + frame.size());
    EXPECT_EQ(rtpSeq, uint16_t{500});
    EXPECT_EQ(pkt1[1], uint8_t{0x80U | 111U}); // talkspurt marker set
    const uint32_t ts1 = satellite::bits::loadBe32(pkt1.data() + 4);
    EXPECT_EQ(ts1, uint32_t{10'000 + 48'000});

    const size_t n2 = opus.packetize(frame, 1'020'000, false, twcc, pkt2, &rtpSeq);
    EXPECT_EQ(n2, n1);
    EXPECT_EQ(rtpSeq, uint16_t{501});
    EXPECT_EQ(pkt2[1], uint8_t{111}); // marker cleared on continuous audio
    const uint32_t ts2 = satellite::bits::loadBe32(pkt2.data() + 4);
    EXPECT_EQ(ts2, ts1 + 960U); // 20 ms at 48 kHz = 960 samples
    EXPECT_EQ(opus.packetsSent(), uint32_t{2});
    EXPECT_EQ(opus.octetsSent(), uint32_t{12});
}

} // namespace

int main() {
    return satellite::test::runMain("test_rtp_packetizer", [] {
        testRtpHeaderAndExtensions();
        testH264SingleNalAndCachedSpsPps();
        testH264FuaFragmentationAndReassembly();
        testOpusRtpPacketizer();
    });
}
