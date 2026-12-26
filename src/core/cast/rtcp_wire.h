// SPDX-License-Identifier: LGPL-3.0-or-later

// RTCP encoder (compound Sender Report + SDES CNAME, RFC 3550) and zero-allocation
// compound RTCP decoder for Receiver Reports, NACK (RFC 4585), PLI (RFC 4585),
// FIR (RFC 5104), transport-wide congestion control feedback, and BYE.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace satellite::cast {

inline constexpr uint8_t RTCP_PT_SR = 200;
inline constexpr uint8_t RTCP_PT_RR = 201;
inline constexpr uint8_t RTCP_PT_SDES = 202;
inline constexpr uint8_t RTCP_PT_BYE = 203;
inline constexpr uint8_t RTCP_PT_RTPFB = 205;
inline constexpr uint8_t RTCP_PT_PSFB = 206;

inline constexpr uint8_t RTCP_FMT_NACK = 1;
inline constexpr uint8_t RTCP_FMT_TWCC = 15;
inline constexpr uint8_t RTCP_FMT_PLI = 1;
inline constexpr uint8_t RTCP_FMT_FIR = 4;

// RFC 5761 §4: distinguish RTCP (PT 192..223) from RTP when rtcp-mux is active.
constexpr bool isRtcpPacket(std::span<const uint8_t> datagram) noexcept {
    if (datagram.size() < 8) return false;
    const uint8_t pt = datagram[1];
    return pt >= 192U && pt <= 223U;
}

// Convert Unix epoch microseconds to 64-bit NTP timestamp (seconds since 1900 in high 32,
// fractional seconds in low 32).
uint64_t unixUsToNtp(uint64_t unixUs) noexcept;
// Middle 32 bits of 64-bit NTP timestamp (RFC 3550 §4 LSR format).
uint32_t ntpCompact(uint64_t ntpTime) noexcept;
// Round-trip time in microseconds from a Receiver Report block's LSR and DLSR.
std::optional<uint32_t> rttFromReportBlockUs(uint64_t nowNtp, uint32_t lsr, uint32_t dlsr) noexcept;

struct SenderReportInfo {
    uint32_t ssrc = 0;
    uint64_t ntpTime = 0;
    uint32_t rtpTimestamp = 0;
    uint32_t packetCount = 0;
    uint32_t octetCount = 0;
    std::string_view cname;
};

// Encodes compound SR + SDES(CNAME) into `out`. Returns bytes written, or 0 if too small.
size_t encodeSenderReportWithSdes(const SenderReportInfo& info, std::span<uint8_t> out) noexcept;

struct RtcpReportBlock {
    uint32_t mediaSsrc = 0;
    uint8_t fractionLost = 0;
    int32_t cumulativeLost = 0;
    uint32_t extHighestSeq = 0;
    uint32_t jitter = 0;
    uint32_t lsr = 0;
    uint32_t dlsr = 0;
};

struct TwccPacketStatus {
    uint16_t seq = 0;
    bool received = false;
    int64_t arrivalUs = 0;
};

struct TwccFeedback {
    static constexpr size_t MAX_PACKETS = 256;

    bool present = false;
    uint16_t baseSeq = 0;
    uint16_t packetStatusCount = 0;
    uint8_t fbPktCount = 0;
    int64_t referenceTimeUs = 0;
    std::array<TwccPacketStatus, MAX_PACKETS> packets{};
    size_t count = 0;
};

struct RtcpInbound {
    static constexpr size_t MAX_REPORT_BLOCKS = 4;
    static constexpr size_t MAX_NACKS = 64;

    std::array<RtcpReportBlock, MAX_REPORT_BLOCKS> reports{};
    size_t reportCount = 0;

    uint32_t nackMediaSsrc = 0;
    std::array<uint16_t, MAX_NACKS> nackSeqs{};
    size_t nackCount = 0;

    bool pli = false;
    uint32_t pliMediaSsrc = 0;

    bool fir = false;
    uint32_t firMediaSsrc = 0;
    uint8_t firSeqNr = 0;

    bool bye = false;
    TwccFeedback twcc;
};

// Parses a compound RTCP packet without heap allocation. Returns true if at least one
// valid RTCP sub-packet was parsed and the compound framing was well-formed.
bool decodeCompoundRtcp(std::span<const uint8_t> packet, RtcpInbound& out) noexcept;

} // namespace satellite::cast
