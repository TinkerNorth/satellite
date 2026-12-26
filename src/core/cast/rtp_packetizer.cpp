// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/rtp_packetizer.h"

#include "core/bits.h"

#include <algorithm>
#include <array>

namespace satellite::cast {

namespace {

constexpr uint8_t RTP_VERSION_BITS = 0x80U;
constexpr uint8_t RTP_EXTENSION_BIT = 0x10U;
constexpr uint8_t RTP_MARKER_BIT = 0x80U;
constexpr uint16_t RFC8285_ONE_BYTE_PROFILE = 0xBEDEU;
constexpr uint8_t NAL_TYPE_IDR = 5;
constexpr uint8_t NAL_TYPE_SPS = 7;
constexpr uint8_t NAL_TYPE_PPS = 8;
constexpr uint8_t NAL_TYPE_AUD = 9;
constexpr uint8_t NAL_TYPE_FUA = 28;
constexpr uint8_t FUA_START_BIT = 0x80U;
constexpr uint8_t FUA_END_BIT = 0x40U;

size_t findStartCode(std::span<const uint8_t> data, size_t from, size_t& prefixLen) noexcept {
    for (size_t i = from; i + 2 < data.size(); ++i) {
        if (data[i] == 0U && data[i + 1] == 0U) {
            if (data[i + 2] == 1U) {
                prefixLen = 3;
                return i;
            }
            if (i + 3 < data.size() && data[i + 2] == 0U && data[i + 3] == 1U) {
                prefixLen = 4;
                return i;
            }
        }
    }
    prefixLen = 0;
    return data.size();
}

void copyMid(std::string_view src, std::array<char, MAX_MID_BYTES>& dst, size_t& len) noexcept {
    len = std::min(src.size(), MAX_MID_BYTES);
    std::copy_n(src.begin(), len, dst.begin());
}

} // namespace

size_t writeRtpHeader(const RtpHeaderConfig& header, std::span<uint8_t> out,
                      size_t* twccOffsetOut) noexcept {
    if (twccOffsetOut != nullptr) *twccOffsetOut = 0;

    const bool hasTwcc = header.twccExtId >= 1 && header.twccExtId <= 14;
    const bool hasPlayout = header.includePlayoutDelay && header.playoutDelayExtId >= 1 &&
                            header.playoutDelayExtId <= 14;
    const bool hasMid = header.midExtId >= 1 && header.midExtId <= 14 && !header.mid.empty() &&
                        header.mid.size() <= MAX_MID_BYTES;
    const bool hasExt = hasTwcc || hasPlayout || hasMid;

    size_t extBodyBytes = 0;
    if (hasTwcc) extBodyBytes += 3;    // 1B header + 2B seq
    if (hasPlayout) extBodyBytes += 4; // 1B header + 3B min/max
    if (hasMid) extBodyBytes += 1 + header.mid.size();
    const size_t extWords = (extBodyBytes + 3U) / 4U;
    const size_t totalBytes = RTP_FIXED_HEADER_BYTES + (hasExt ? 4U + extWords * 4U : 0U);
    if (out.size() < totalBytes) return 0;

    out[0] = bits::lowByte(bits::u32(RTP_VERSION_BITS) | (hasExt ? RTP_EXTENSION_BIT : 0U));
    out[1] = bits::lowByte((header.marker ? bits::u32(RTP_MARKER_BIT) : 0U) |
                           (bits::u32(header.payloadType) & 0x7FU));
    bits::storeBe16(out.data() + 2, header.seq);
    bits::storeBe32(out.data() + 4, header.timestamp);
    bits::storeBe32(out.data() + 8, header.ssrc);

    if (!hasExt) return RTP_FIXED_HEADER_BYTES;

    size_t pos = RTP_FIXED_HEADER_BYTES;
    bits::storeBe16(out.data() + pos, RFC8285_ONE_BYTE_PROFILE);
    bits::storeBe16(out.data() + pos + 2, static_cast<uint16_t>(extWords));
    pos += 4;

    if (hasTwcc) {
        out[pos++] = bits::lowByte((bits::u32(header.twccExtId) << 4U) | 1U);
        if (twccOffsetOut != nullptr) *twccOffsetOut = pos;
        bits::storeBe16(out.data() + pos, header.twccSeq);
        pos += 2;
    }
    if (hasPlayout) {
        // WebRTC playout-delay: 12-bit min (10 ms units) followed by 12-bit max (10 ms units).
        const uint32_t minVal = bits::u32(header.playoutMin10ms) & 0xFFFU;
        const uint32_t maxVal = bits::u32(header.playoutMax10ms) & 0xFFFU;
        out[pos++] = bits::lowByte((bits::u32(header.playoutDelayExtId) << 4U) | 2U);
        out[pos++] = bits::lowByte(minVal >> 4U);
        out[pos++] = bits::lowByte(((minVal & 0x0FU) << 4U) | (maxVal >> 8U));
        out[pos++] = bits::lowByte(maxVal);
    }
    if (hasMid) {
        out[pos++] = bits::lowByte((bits::u32(header.midExtId) << 4U) |
                                   static_cast<uint32_t>(header.mid.size() - 1U));
        std::copy_n(reinterpret_cast<const uint8_t*>(header.mid.data()), header.mid.size(),
                    out.data() + pos);
        pos += header.mid.size();
    }
    while (pos < totalBytes) out[pos++] = 0U;
    return totalBytes;
}

H264RtpPacketizer::H264RtpPacketizer(const Config& config) noexcept
    : payloadType_(config.payloadType), ssrc_(config.ssrc), extensions_(config.extensions),
      maxPacketBytes_(std::clamp<size_t>(config.maxPacketBytes, 256, RTP_MAX_PACKET_BYTES)),
      seq_(config.startSeq), baseTimestamp_(config.startTimestamp) {
    copyMid(config.mid, mid_, midLen_);
}

uint32_t H264RtpPacketizer::rtpTimestampFor(uint64_t captureUs) const noexcept {
    // 90 kHz video RTP clock.
    const uint64_t ticks = (captureUs * 90ULL + 500ULL) / 1000ULL;
    return baseTimestamp_ + static_cast<uint32_t>(ticks & UINT32_MAX);
}

void H264RtpPacketizer::emitNalUnit(std::span<const uint8_t> nal, uint32_t timestamp,
                                    bool isLastOfFrame, uint16_t& twccSeq,
                                    std::span<uint8_t> scratch, EmitFn emit, void* ctx,
                                    uint32_t& emitted) noexcept {
    if (nal.empty()) return;
    const size_t limit = std::min(scratch.size(), maxPacketBytes_);
    RtpHeaderConfig hdr;
    hdr.payloadType = payloadType_;
    hdr.timestamp = timestamp;
    hdr.ssrc = ssrc_;
    hdr.twccExtId = extensions_.twcc;
    hdr.playoutDelayExtId = extensions_.playoutDelay;
    hdr.includePlayoutDelay = true; // 0, 0: render as soon as decoded
    hdr.midExtId = extensions_.mid;
    hdr.mid = midView();

    // Probe header size once using a dry run on `scratch`.
    size_t twccOff = 0;
    const size_t headerLen = writeRtpHeader(hdr, scratch.first(limit), &twccOff);
    if (headerLen == 0 || limit <= headerLen + 2) return;
    const size_t maxPayload = limit - headerLen;

    if (nal.size() <= maxPayload) {
        hdr.marker = isLastOfFrame;
        hdr.seq = seq_++;
        hdr.twccSeq = twccSeq++;
        const size_t written = writeRtpHeader(hdr, scratch.first(limit), &twccOff);
        std::copy(nal.begin(), nal.end(), scratch.data() + written);
        const size_t pktBytes = written + nal.size();
        packetsSent_++;
        octetsSent_ += static_cast<uint32_t>(nal.size());
        emitted++;
        emit(ctx, {scratch.first(pktBytes), hdr.seq, hdr.twccSeq, twccOff, hdr.marker});
        return;
    }

    // RFC 6184 §5.8 FU-A fragmentation.
    const uint8_t nalHeader = nal[0];
    const uint8_t fuIndicator =
        bits::lowByte((bits::u32(nalHeader) & 0xE0U) | bits::u32(NAL_TYPE_FUA));
    const uint8_t nalType = bits::lowByte(bits::u32(nalHeader) & 0x1FU);
    const std::span<const uint8_t> body = nal.subspan(1);
    const size_t maxFrag = maxPayload - 2;

    size_t offset = 0;
    while (offset < body.size()) {
        const bool isStart = offset == 0;
        const size_t chunk = std::min(maxFrag, body.size() - offset);
        const bool isEnd = offset + chunk == body.size();
        hdr.marker = isLastOfFrame && isEnd;
        hdr.seq = seq_++;
        hdr.twccSeq = twccSeq++;
        const size_t written = writeRtpHeader(hdr, scratch.first(limit), &twccOff);
        scratch[written] = fuIndicator;
        scratch[written + 1] =
            bits::lowByte((isStart ? bits::u32(FUA_START_BIT) : 0U) |
                          (isEnd ? bits::u32(FUA_END_BIT) : 0U) | bits::u32(nalType));
        std::copy_n(body.data() + offset, chunk, scratch.data() + written + 2);
        const size_t payloadLen = 2 + chunk;
        const size_t pktBytes = written + payloadLen;
        packetsSent_++;
        octetsSent_ += static_cast<uint32_t>(payloadLen);
        emitted++;
        emit(ctx, {scratch.first(pktBytes), hdr.seq, hdr.twccSeq, twccOff, hdr.marker});
        offset += chunk;
    }
}

uint32_t H264RtpPacketizer::packetize(std::span<const uint8_t> annexB, uint64_t captureUs,
                                      uint16_t& twccSeq, std::span<uint8_t> scratch, EmitFn emit,
                                      void* ctx) noexcept {
    if (annexB.empty() || emit == nullptr) return 0;

    std::array<std::span<const uint8_t>, MAX_NALUS_PER_FRAME> nalus{};
    size_t naluCount = 0;
    bool hasSps = false;
    bool hasPps = false;
    bool hasIdr = false;

    size_t prefixLen = 0;
    size_t start = findStartCode(annexB, 0, prefixLen);
    while (start < annexB.size() && naluCount < MAX_NALUS_PER_FRAME) {
        const size_t nalBegin = start + prefixLen;
        size_t nextPrefix = 0;
        const size_t nextStart = findStartCode(annexB, nalBegin, nextPrefix);
        size_t nalEnd = nextStart;
        // Strip trailing zero bytes that precede a 3-byte start code (forming a 4-byte one).
        while (nalEnd > nalBegin && annexB[nalEnd - 1] == 0U) --nalEnd;
        if (nalEnd > nalBegin) {
            const std::span<const uint8_t> nal = annexB.subspan(nalBegin, nalEnd - nalBegin);
            const uint8_t nalType = bits::lowByte(bits::u32(nal[0]) & 0x1FU);
            if (nalType == NAL_TYPE_SPS) {
                hasSps = true;
                if (nal.size() <= MAX_PARAM_SET_BYTES) {
                    std::copy(nal.begin(), nal.end(), sps_.begin());
                    spsLen_ = nal.size();
                }
            } else if (nalType == NAL_TYPE_PPS) {
                hasPps = true;
                if (nal.size() <= MAX_PARAM_SET_BYTES) {
                    std::copy(nal.begin(), nal.end(), pps_.begin());
                    ppsLen_ = nal.size();
                }
            } else if (nalType == NAL_TYPE_IDR) {
                hasIdr = true;
            }
            if (nalType != NAL_TYPE_AUD) { nalus[naluCount++] = nal; }
        }
        start = nextStart;
        prefixLen = nextPrefix;
    }
    if (naluCount == 0) return 0;

    const uint32_t timestamp = rtpTimestampFor(captureUs);
    uint32_t emitted = 0;
    if (hasIdr && !hasSps && spsLen_ > 0) {
        emitNalUnit(std::span(sps_).first(spsLen_), timestamp, false, twccSeq, scratch, emit, ctx,
                    emitted);
    }
    if (hasIdr && !hasPps && ppsLen_ > 0) {
        emitNalUnit(std::span(pps_).first(ppsLen_), timestamp, false, twccSeq, scratch, emit, ctx,
                    emitted);
    }
    for (size_t i = 0; i < naluCount; ++i) {
        emitNalUnit(nalus[i], timestamp, i + 1 == naluCount, twccSeq, scratch, emit, ctx, emitted);
    }
    return emitted;
}

OpusRtpPacketizer::OpusRtpPacketizer(const Config& config) noexcept
    : payloadType_(config.payloadType), ssrc_(config.ssrc), extensions_(config.extensions),
      samplesPerPacket_(std::clamp(config.ptimeMs, 5U, 60U) * 48U), seq_(config.startSeq),
      baseTimestamp_(config.startTimestamp), nextTimestamp_(config.startTimestamp) {
    copyMid(config.mid, mid_, midLen_);
}

uint32_t OpusRtpPacketizer::rtpTimestampFor(uint64_t captureUs) const noexcept {
    const uint64_t ticks = (captureUs * 48ULL + 500ULL) / 1000ULL;
    return baseTimestamp_ + static_cast<uint32_t>(ticks & UINT32_MAX);
}

size_t OpusRtpPacketizer::packetize(std::span<const uint8_t> opus, uint64_t captureUs,
                                    bool startOfTalkspurt, uint16_t& twccSeq,
                                    std::span<uint8_t> out, uint16_t* rtpSeqOut) noexcept {
    if (opus.empty()) return 0;
    uint32_t timestamp = nextTimestamp_;
    if (!started_ || startOfTalkspurt) {
        const uint32_t fromClock = rtpTimestampFor(captureUs);
        if (!started_ || static_cast<int32_t>(fromClock - nextTimestamp_) > 0) {
            timestamp = fromClock;
        }
        started_ = true;
    }
    nextTimestamp_ = timestamp + samplesPerPacket_;

    RtpHeaderConfig hdr;
    hdr.payloadType = payloadType_;
    hdr.marker = startOfTalkspurt;
    hdr.seq = seq_++;
    hdr.timestamp = timestamp;
    hdr.ssrc = ssrc_;
    hdr.twccExtId = extensions_.twcc;
    hdr.twccSeq = twccSeq++;
    hdr.midExtId = extensions_.mid;
    hdr.mid = midView();

    const size_t headerLen = writeRtpHeader(hdr, out);
    if (headerLen == 0 || out.size() < headerLen + opus.size()) return 0;
    std::copy(opus.begin(), opus.end(), out.data() + headerLen);
    if (rtpSeqOut != nullptr) *rtpSeqOut = hdr.seq;
    packetsSent_++;
    octetsSent_ += static_cast<uint32_t>(opus.size());
    return headerLen + opus.size();
}

} // namespace satellite::cast
