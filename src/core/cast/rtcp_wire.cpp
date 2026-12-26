// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/rtcp_wire.h"

#include "core/bits.h"

#include <algorithm>
#include <array>

namespace satellite::cast {

namespace {

constexpr uint64_t NTP_UNIX_EPOCH_OFFSET_S = 2'208'988'800ULL;
constexpr uint64_t US_PER_SECOND = 1'000'000ULL;
constexpr uint32_t MAX_RTT_US = 5'000'000U;
constexpr uint8_t RTCP_VERSION_BITS = 0x80U;
constexpr uint8_t RTCP_PADDING_BIT = 0x20U;
constexpr size_t RTCP_COMMON_HEADER_BYTES = 4;
constexpr size_t SR_BYTES = 28;
constexpr size_t REPORT_BLOCK_BYTES = 24;
constexpr int64_t TWCC_REF_UNIT_US = 64'000;
constexpr int64_t TWCC_DELTA_UNIT_US = 250;
constexpr uint8_t SDES_ITEM_CNAME = 1;

void parseReportBlocks(std::span<const uint8_t> body, uint8_t count, RtcpInbound& out) noexcept {
    size_t pos = 0;
    for (uint8_t i = 0; i < count && pos + REPORT_BLOCK_BYTES <= body.size(); ++i) {
        if (out.reportCount < RtcpInbound::MAX_REPORT_BLOCKS) {
            RtcpReportBlock& blk = out.reports[out.reportCount++];
            blk.mediaSsrc = bits::loadBe32(body.data() + pos);
            blk.fractionLost = body[pos + 4];
            const uint32_t rawLost = (bits::u32(body[pos + 5]) << 16U) |
                                     (bits::u32(body[pos + 6]) << 8U) | bits::u32(body[pos + 7]);
            // Sign-extend 24-bit cumulative lost count (RFC 3550 §6.4.1).
            const uint32_t signedLost =
                bits::anySet(rawLost, 0x800000U) ? (rawLost | 0xFF000000U) : rawLost;
            blk.cumulativeLost = bits::asInt32(signedLost);
            blk.extHighestSeq = bits::loadBe32(body.data() + pos + 8);
            blk.jitter = bits::loadBe32(body.data() + pos + 12);
            blk.lsr = bits::loadBe32(body.data() + pos + 16);
            blk.dlsr = bits::loadBe32(body.data() + pos + 20);
        }
        pos += REPORT_BLOCK_BYTES;
    }
}

void parseNack(std::span<const uint8_t> fci, uint32_t mediaSsrc, RtcpInbound& out) noexcept {
    if (fci.size() < 4) return;
    out.nackMediaSsrc = mediaSsrc;
    for (size_t pos = 0; pos + 4 <= fci.size(); pos += 4) {
        const uint16_t pid = bits::loadBe16(fci.data() + pos);
        const uint16_t blp = bits::loadBe16(fci.data() + pos + 2);
        if (out.nackCount < RtcpInbound::MAX_NACKS) out.nackSeqs[out.nackCount++] = pid;
        for (uint32_t bit = 0; bit < 16U; ++bit) {
            if (bits::anySet(bits::u32(blp), 1U << bit) && out.nackCount < RtcpInbound::MAX_NACKS) {
                out.nackSeqs[out.nackCount++] = bits::low16(bits::u32(pid) + 1U + bit);
            }
        }
    }
}

void parseFir(std::span<const uint8_t> fci, uint32_t mediaSsrc, RtcpInbound& out) noexcept {
    if (fci.size() < 8) return;
    out.fir = true;
    const uint32_t fciSsrc = bits::loadBe32(fci.data());
    out.firMediaSsrc = fciSsrc != 0U ? fciSsrc : mediaSsrc;
    out.firSeqNr = fci[4];
}

void parseTwcc(std::span<const uint8_t> fci, RtcpInbound& out) noexcept {
    // Header: baseSeq(2) + packetStatusCount(2) + refTime(3) + fbPktCount(1) = 8 bytes.
    if (fci.size() < 8) return;
    const uint16_t baseSeq = bits::loadBe16(fci.data());
    const uint16_t statusCount = bits::loadBe16(fci.data() + 2);
    if (statusCount == 0) return;

    const uint32_t rawRef =
        (bits::u32(fci[4]) << 16U) | (bits::u32(fci[5]) << 8U) | bits::u32(fci[6]);
    const uint32_t extRef = bits::anySet(rawRef, 0x800000U) ? (rawRef | 0xFF000000U) : rawRef;
    const int64_t refTimeUs = static_cast<int64_t>(bits::asInt32(extRef)) * TWCC_REF_UNIT_US;
    const uint8_t fbPktCount = fci[7];

    // First pass: decode status chunks (symbols 0=not recv, 1=small delta, 2=large delta).
    std::array<uint8_t, TwccFeedback::MAX_PACKETS> symbols{};
    const size_t wanted = std::min<size_t>(statusCount, TwccFeedback::MAX_PACKETS);
    size_t decodedTotal = 0;
    size_t pos = 8;
    while (decodedTotal < statusCount) {
        if (pos + 2 > fci.size()) return;
        const uint16_t chunk = bits::loadBe16(fci.data() + pos);
        pos += 2;
        const bool isVector = bits::anySet(bits::u32(chunk), 0x8000U);
        if (!isVector) {
            // Run-length chunk: T=0, S(2 bits), L(13 bits).
            const uint8_t sym = bits::lowByte((bits::u32(chunk) >> 13U) & 0x03U);
            const auto run = static_cast<size_t>(bits::u32(chunk) & 0x1FFFU);
            if (run == 0 || sym == 3U) return;
            const size_t take = std::min<size_t>(run, statusCount - decodedTotal);
            for (size_t i = 0; i < take; ++i) {
                if (decodedTotal + i < wanted) symbols[decodedTotal + i] = sym;
            }
            decodedTotal += take;
        } else {
            // Status vector chunk: T=1, S(1 bit): 0 -> 14x1-bit, 1 -> 7x2-bit.
            const bool twoBit = bits::anySet(bits::u32(chunk), 0x4000U);
            const size_t countInChunk = twoBit ? 7U : 14U;
            const size_t take = std::min<size_t>(countInChunk, statusCount - decodedTotal);
            for (size_t i = 0; i < take; ++i) {
                const uint8_t sym =
                    twoBit ? bits::lowByte((bits::u32(chunk) >> (12U - 2U * i)) & 0x03U)
                           : bits::lowByte((bits::u32(chunk) >> (13U - i)) & 0x01U);
                if (sym == 3U) return;
                if (decodedTotal + i < wanted) symbols[decodedTotal + i] = sym;
            }
            decodedTotal += take;
        }
    }

    // Second pass: read receive deltas for received packets (symbols 1 and 2).
    TwccFeedback fb;
    fb.present = true;
    fb.baseSeq = baseSeq;
    fb.packetStatusCount = statusCount;
    fb.fbPktCount = fbPktCount;
    fb.referenceTimeUs = refTimeUs;

    int64_t runningUs = refTimeUs;
    for (size_t i = 0; i < wanted; ++i) {
        TwccPacketStatus& entry = fb.packets[i];
        entry.seq = bits::low16(bits::u32(baseSeq) + static_cast<uint32_t>(i));
        if (symbols[i] == 0U) {
            entry.received = false;
            entry.arrivalUs = 0;
        } else if (symbols[i] == 1U) {
            if (pos + 1 > fci.size()) return;
            runningUs += static_cast<int64_t>(fci[pos++]) * TWCC_DELTA_UNIT_US;
            entry.received = true;
            entry.arrivalUs = runningUs;
        } else {
            if (pos + 2 > fci.size()) return;
            const int16_t delta = bits::asInt16(bits::loadBe16(fci.data() + pos));
            pos += 2;
            runningUs += static_cast<int64_t>(delta) * TWCC_DELTA_UNIT_US;
            entry.received = true;
            entry.arrivalUs = runningUs;
        }
    }
    fb.count = wanted;
    out.twcc = fb;
}

} // namespace

uint64_t unixUsToNtp(uint64_t unixUs) noexcept {
    const uint64_t sec = (unixUs / US_PER_SECOND) + NTP_UNIX_EPOCH_OFFSET_S;
    const uint64_t remUs = unixUs % US_PER_SECOND;
    const uint64_t frac = (remUs << 32U) / US_PER_SECOND;
    return (sec << 32U) | (frac & 0xFFFFFFFFULL);
}

uint32_t ntpCompact(uint64_t ntpTime) noexcept {
    return static_cast<uint32_t>((ntpTime >> 16U) & 0xFFFFFFFFULL);
}

std::optional<uint32_t> rttFromReportBlockUs(uint64_t nowNtp, uint32_t lsr,
                                             uint32_t dlsr) noexcept {
    if (lsr == 0U) return std::nullopt;
    const uint32_t nowCompact = ntpCompact(nowNtp);
    const uint32_t diff = nowCompact - lsr - dlsr;
    // Reject negative (wrapped high bit set) or absurd (> 5 s) RTTs.
    if (bits::anySet(diff, 0x80000000U)) return std::nullopt;
    const uint64_t rttUs = (uint64_t{diff} * US_PER_SECOND) >> 16U;
    if (rttUs > MAX_RTT_US) return std::nullopt;
    return static_cast<uint32_t>(rttUs);
}

size_t encodeSenderReportWithSdes(const SenderReportInfo& info, std::span<uint8_t> out) noexcept {
    const size_t cnameLen = std::min<size_t>(info.cname.size(), 255);
    // SDES chunk: SSRC(4) + CNAME(1 + 1 + cnameLen) + END(1), padded to 32-bit boundary.
    const size_t sdesBody = ((4U + 2U + cnameLen + 1U) + 3U) & ~size_t{3U};
    const size_t sdesTotal = RTCP_COMMON_HEADER_BYTES + sdesBody;
    const size_t total = SR_BYTES + sdesTotal;
    if (out.size() < total) return 0;

    // Sender Report (PT=200, RC=0, length = 6 words -> 28 bytes).
    out[0] = RTCP_VERSION_BITS;
    out[1] = RTCP_PT_SR;
    bits::storeBe16(out.data() + 2, 6U);
    bits::storeBe32(out.data() + 4, info.ssrc);
    bits::storeBe64(out.data() + 8, info.ntpTime);
    bits::storeBe32(out.data() + 16, info.rtpTimestamp);
    bits::storeBe32(out.data() + 20, info.packetCount);
    bits::storeBe32(out.data() + 24, info.octetCount);

    // SDES (PT=202, SC=1).
    size_t pos = SR_BYTES;
    out[pos] = bits::lowByte(bits::u32(RTCP_VERSION_BITS) | 1U);
    out[pos + 1] = RTCP_PT_SDES;
    bits::storeBe16(out.data() + pos + 2, static_cast<uint16_t>(sdesBody / 4U));
    bits::storeBe32(out.data() + pos + 4, info.ssrc);
    out[pos + 8] = SDES_ITEM_CNAME;
    out[pos + 9] = static_cast<uint8_t>(cnameLen);
    std::copy_n(reinterpret_cast<const uint8_t*>(info.cname.data()), cnameLen,
                out.data() + pos + 10);
    std::fill(out.begin() + static_cast<std::ptrdiff_t>(pos + 10 + cnameLen),
              out.begin() + static_cast<std::ptrdiff_t>(total), uint8_t{0});
    return total;
}

bool decodeCompoundRtcp(std::span<const uint8_t> packet, RtcpInbound& out) noexcept {
    out = {};
    if (packet.size() < RTCP_COMMON_HEADER_BYTES) return false;

    size_t pos = 0;
    size_t parsedPackets = 0;
    while (pos < packet.size()) {
        if (packet.size() - pos < RTCP_COMMON_HEADER_BYTES) return false;
        const uint8_t b0 = packet[pos];
        if ((bits::u32(b0) & 0xC0U) != RTCP_VERSION_BITS) return false;
        const bool padded = bits::anySet(b0, RTCP_PADDING_BIT);
        const uint8_t countOrFmt = bits::lowByte(bits::u32(b0) & 0x1FU);
        const uint8_t pt = packet[pos + 1];
        const size_t subLen =
            (static_cast<size_t>(bits::loadBe16(packet.data() + pos + 2)) + 1U) * 4U;
        if (subLen > packet.size() - pos) return false;

        size_t payloadEnd = pos + subLen;
        if (padded) {
            if (subLen <= RTCP_COMMON_HEADER_BYTES) return false;
            const uint8_t padLen = packet[payloadEnd - 1];
            if (padLen == 0U || padLen > subLen - RTCP_COMMON_HEADER_BYTES) return false;
            payloadEnd -= padLen;
        }
        const std::span<const uint8_t> subBody = packet.subspan(
            pos + RTCP_COMMON_HEADER_BYTES, payloadEnd - (pos + RTCP_COMMON_HEADER_BYTES));

        if (pt == RTCP_PT_RR) {
            // SSRC(4) + RC * 24-byte report blocks.
            if (subBody.size() >= 4) parseReportBlocks(subBody.subspan(4), countOrFmt, out);
        } else if (pt == RTCP_PT_SR) {
            // SSRC(4) + sender info(20) + RC * 24-byte report blocks.
            if (subBody.size() >= 24) parseReportBlocks(subBody.subspan(24), countOrFmt, out);
        } else if (pt == RTCP_PT_RTPFB) {
            if (subBody.size() >= 8) {
                const uint32_t mediaSsrc = bits::loadBe32(subBody.data() + 4);
                const std::span<const uint8_t> fci = subBody.subspan(8);
                if (countOrFmt == RTCP_FMT_NACK) {
                    parseNack(fci, mediaSsrc, out);
                } else if (countOrFmt == RTCP_FMT_TWCC) {
                    parseTwcc(fci, out);
                }
            }
        } else if (pt == RTCP_PT_PSFB) {
            if (subBody.size() >= 8) {
                const uint32_t mediaSsrc = bits::loadBe32(subBody.data() + 4);
                if (countOrFmt == RTCP_FMT_PLI) {
                    out.pli = true;
                    out.pliMediaSsrc = mediaSsrc;
                } else if (countOrFmt == RTCP_FMT_FIR) {
                    parseFir(subBody.subspan(8), mediaSsrc, out);
                }
            }
        } else if (pt == RTCP_PT_BYE) {
            out.bye = true;
        }

        pos += subLen;
        parsedPackets++;
    }
    return parsedPackets > 0;
}

} // namespace satellite::cast
