// SPDX-License-Identifier: LGPL-3.0-or-later
// RTCP compound SR+SDES encoder, NTP/RTT math, and compound RR/NACK/PLI/FIR/TWCC/BYE decoder.
#include "core/bits.h"
#include "core/cast/rtcp_wire.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <vector>

using namespace satellite::cast;

namespace {

void appendBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v >> 8U));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void appendBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void testNtpAndRttMath() {
    TEST("ntp_and_rtt_math");
    // Unix epoch 0 -> NTP 2208988800.0.
    const uint64_t ntp0 = unixUsToNtp(0);
    EXPECT_EQ(ntp0 >> 32U, uint64_t{2'208'988'800ULL});
    EXPECT_EQ(ntp0 & 0xFFFFFFFFULL, uint64_t{0});

    // 1.5 s after Unix epoch -> fractional half = 0x80000000.
    const uint64_t ntpSent = unixUsToNtp(1'500'000);
    EXPECT_EQ(ntpSent >> 32U, uint64_t{2'208'988'801ULL});
    EXPECT_EQ(ntpSent & 0xFFFFFFFFULL, uint64_t{0x80000000ULL});

    // Simulate 25 ms network RTT + 10 ms receiver hold (DLSR).
    const uint32_t lsr = ntpCompact(ntpSent);
    const auto dlsr = static_cast<uint32_t>((10'000ULL << 16U) / 1'000'000ULL);
    const uint64_t ntpNow = unixUsToNtp(1'535'000);
    const auto rtt = rttFromReportBlockUs(ntpNow, lsr, dlsr);
    EXPECT(rtt.has_value());
    if (rtt) { EXPECT(*rtt >= 24'900U && *rtt <= 25'100U); }

    // LSR=0 or negative RTT returns nothing.
    EXPECT(!rttFromReportBlockUs(ntpNow, 0, 0).has_value());
    EXPECT(!rttFromReportBlockUs(ntpSent, lsr, 0x00100000U).has_value());
}

void testSrSdesAndRtcpMuxClassification() {
    TEST("sr_sdes_and_rtcp_mux_classification");
    SenderReportInfo info;
    info.ssrc = 0x11223344U;
    info.ntpTime = unixUsToNtp(1'700'000'000'000'000ULL);
    info.rtpTimestamp = 900'000;
    info.packetCount = 42;
    info.octetCount = 50'000;
    info.cname = "satellite-cast";

    std::array<uint8_t, 128> buf{};
    const size_t n = encodeSenderReportWithSdes(info, buf);
    EXPECT(n > 28U && (n % 4U) == 0U);
    EXPECT(isRtcpPacket(std::span(buf).first(n)));

    // Verify RTP payload types (e.g. 96, 111) are NOT classified as RTCP under RFC 5761.
    std::array<uint8_t, 12> rtpPkt = {0x80, 96, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1};
    EXPECT(!isRtcpPacket(rtpPkt));
    rtpPkt[1] = 0x80U | 96U; // marker=1, PT=96 -> byte is 224 (> 223)
    EXPECT(!isRtcpPacket(rtpPkt));

    // Compound SR+SDES decodes cleanly.
    RtcpInbound parsed;
    EXPECT(decodeCompoundRtcp(std::span(buf).first(n), parsed));
    EXPECT_EQ(parsed.reportCount, size_t{0});
    EXPECT(!parsed.bye);
}

void testCompoundRrNackPliFirBye() {
    TEST("compound_rr_nack_pli_fir_bye");
    std::vector<uint8_t> pkt;

    // 1. Receiver Report with 1 report block (negative 24-bit cumulativeLost = -5 -> 0xFFFFFB).
    pkt.push_back(0x81); // V=2, RC=1
    pkt.push_back(RTCP_PT_RR);
    appendBe16(pkt, 7);           // 32 bytes total
    appendBe32(pkt, 0x01020304U); // receiver SSRC
    appendBe32(pkt, 0xAABBCCDDU); // media SSRC
    pkt.push_back(12);            // fractionLost
    pkt.push_back(0xFF);
    pkt.push_back(0xFF);
    pkt.push_back(0xFB);          // -5
    appendBe32(pkt, 1024);        // extHighestSeq
    appendBe32(pkt, 333);         // jitter
    appendBe32(pkt, 0x12345678U); // LSR
    appendBe32(pkt, 0x00001000U); // DLSR

    // 2. NACK for PID=65534, BLP=0b0000'0000'0000'0101 -> lost 65534, 65535, 1.
    pkt.push_back(0x80U | RTCP_FMT_NACK);
    pkt.push_back(RTCP_PT_RTPFB);
    appendBe16(pkt, 3); // 16 bytes
    appendBe32(pkt, 0x01020304U);
    appendBe32(pkt, 0xAABBCCDDU);
    appendBe16(pkt, 65534);
    appendBe16(pkt, 0x0005);

    // 3. PLI.
    pkt.push_back(0x80U | RTCP_FMT_PLI);
    pkt.push_back(RTCP_PT_PSFB);
    appendBe16(pkt, 2); // 12 bytes
    appendBe32(pkt, 0x01020304U);
    appendBe32(pkt, 0xAABBCCDDU);

    // 4. FIR with seqNr=7.
    pkt.push_back(0x80U | RTCP_FMT_FIR);
    pkt.push_back(RTCP_PT_PSFB);
    appendBe16(pkt, 4); // 20 bytes
    appendBe32(pkt, 0x01020304U);
    appendBe32(pkt, 0x00000000U);
    appendBe32(pkt, 0xAABBCCDDU); // target SSRC in FCI
    pkt.push_back(7);
    pkt.push_back(0);
    pkt.push_back(0);
    pkt.push_back(0);

    // 5. BYE with padding (4 bytes of padding).
    pkt.push_back(0x80U | 0x20U | 1U); // V=2, P=1, SC=1
    pkt.push_back(RTCP_PT_BYE);
    appendBe16(pkt, 2); // 12 bytes
    appendBe32(pkt, 0x01020304U);
    pkt.push_back(0);
    pkt.push_back(0);
    pkt.push_back(0);
    pkt.push_back(4); // pad length

    RtcpInbound in;
    EXPECT(decodeCompoundRtcp(pkt, in));
    EXPECT_EQ(in.reportCount, size_t{1});
    EXPECT_EQ(in.reports[0].mediaSsrc, uint32_t{0xAABBCCDDU});
    EXPECT_EQ(in.reports[0].fractionLost, uint8_t{12});
    EXPECT_EQ(in.reports[0].cumulativeLost, int32_t{-5});
    EXPECT_EQ(in.reports[0].lsr, uint32_t{0x12345678U});
    EXPECT_EQ(in.reports[0].dlsr, uint32_t{0x00001000U});

    EXPECT_EQ(in.nackMediaSsrc, uint32_t{0xAABBCCDDU});
    EXPECT_EQ(in.nackCount, size_t{3});
    EXPECT_EQ(in.nackSeqs[0], uint16_t{65534});
    EXPECT_EQ(in.nackSeqs[1], uint16_t{65535});
    EXPECT_EQ(in.nackSeqs[2], uint16_t{1});

    EXPECT(in.pli);
    EXPECT_EQ(in.pliMediaSsrc, uint32_t{0xAABBCCDDU});
    EXPECT(in.fir);
    EXPECT_EQ(in.firMediaSsrc, uint32_t{0xAABBCCDDU});
    EXPECT_EQ(in.firSeqNr, uint8_t{7});
    EXPECT(in.bye);
}

void testTwccRunLengthAndStatusVectors() {
    TEST("twcc_run_length_and_status_vectors");
    // Build a TWCC feedback for 5 packets starting at seq 65534:
    //   seq 65534: small delta (+4 -> +1000 us)
    //   seq 65535: small delta (+8 -> +2000 us)
    //   seq 0:     not received
    //   seq 1:     large negative delta (-2 -> -500 us, out-of-order arrival)
    //   seq 2:     small delta (+12 -> +3000 us)
    // Chunk 1: run-length of 2x small-delta (T=0, S=1, L=2 -> 0x2002)
    // Chunk 2: 2-bit status vector (T=1, S=1): [0(not recv), 2(large), 1(small), 0, 0, 0, 0]
    //          bits: 11 | 00 | 10 | 01 | 00 | 00 | 00 | 00 = 0xC900
    // Ref time = 100 (100 * 64000 us = 6,400,000 us), fbPktCount = 3.
    std::vector<uint8_t> fci;
    appendBe16(fci, 65534);
    appendBe16(fci, 5);
    fci.push_back(0);
    fci.push_back(0);
    fci.push_back(100);
    fci.push_back(3);
    appendBe16(fci, 0x2002);
    appendBe16(fci, 0xC900);
    // Receive deltas: +4 (1B), +8 (1B), -2 (2B = 0xFFFE), +12 (1B)
    fci.push_back(4);
    fci.push_back(8);
    appendBe16(fci, 0xFFFE);
    fci.push_back(12);
    // Pad FCI to 32-bit boundary (5 delta bytes -> add 3 pad bytes with P=1).
    fci.push_back(0);
    fci.push_back(0);
    fci.push_back(3);

    std::vector<uint8_t> pkt;
    pkt.push_back(0x80U | 0x20U | RTCP_FMT_TWCC); // V=2, P=1, FMT=15
    pkt.push_back(RTCP_PT_RTPFB);
    const size_t bodyWords = (8U + fci.size()) / 4U;
    appendBe16(pkt, static_cast<uint16_t>(bodyWords));
    appendBe32(pkt, 0x11111111U);
    appendBe32(pkt, 0x22222222U);
    pkt.insert(pkt.end(), fci.begin(), fci.end());

    RtcpInbound in;
    EXPECT(decodeCompoundRtcp(pkt, in));
    EXPECT(in.twcc.present);
    EXPECT_EQ(in.twcc.baseSeq, uint16_t{65534});
    EXPECT_EQ(in.twcc.count, size_t{5});
    EXPECT_EQ(in.twcc.fbPktCount, uint8_t{3});
    EXPECT_EQ(in.twcc.referenceTimeUs, int64_t{6'400'000});

    EXPECT(in.twcc.packets[0].received);
    EXPECT_EQ(in.twcc.packets[0].seq, uint16_t{65534});
    EXPECT_EQ(in.twcc.packets[0].arrivalUs, int64_t{6'401'000});

    EXPECT(in.twcc.packets[1].received);
    EXPECT_EQ(in.twcc.packets[1].seq, uint16_t{65535});
    EXPECT_EQ(in.twcc.packets[1].arrivalUs, int64_t{6'403'000});

    EXPECT(!in.twcc.packets[2].received);
    EXPECT_EQ(in.twcc.packets[2].seq, uint16_t{0});

    EXPECT(in.twcc.packets[3].received);
    EXPECT_EQ(in.twcc.packets[3].seq, uint16_t{1});
    EXPECT_EQ(in.twcc.packets[3].arrivalUs, int64_t{6'402'500});

    EXPECT(in.twcc.packets[4].received);
    EXPECT_EQ(in.twcc.packets[4].seq, uint16_t{2});
    EXPECT_EQ(in.twcc.packets[4].arrivalUs, int64_t{6'405'500});

    // Truncated / malformed packets must be rejected cleanly.
    EXPECT(!decodeCompoundRtcp(std::span(pkt).first(3), in));
    std::vector<uint8_t> badVer = pkt;
    badVer[0] = 0x40; // V=1
    EXPECT(!decodeCompoundRtcp(badVer, in));
}

} // namespace

int main() {
    return satellite::test::runMain("test_rtcp_wire", [] {
        testNtpAndRttMath();
        testSrSdesAndRtcpMuxClassification();
        testCompoundRrNackPliFirBye();
        testTwccRunLengthAndStatusVectors();
    });
}
