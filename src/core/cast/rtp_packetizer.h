// SPDX-License-Identifier: LGPL-3.0-or-later

// RTP packetization for H.264 Annex B (RFC 6184 mode 1: single NAL unit and FU-A)
// and Opus (RFC 7587), with RFC 8285 1-byte header extensions for transport-wide
// sequence numbers, low-latency playout delay (0, 0), and MID.
// Pure core and allocation-free: runs directly on ScreenSend.
#pragma once

#include "core/cast/webrtc_sdp.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace satellite::cast {

inline constexpr size_t RTP_FIXED_HEADER_BYTES = 12;
inline constexpr size_t RTP_SRTP_TAG_RESERVE_BYTES = 16;
inline constexpr size_t RTP_MAX_DATAGRAM_BYTES = 1200;
inline constexpr size_t RTP_MAX_PACKET_BYTES = RTP_MAX_DATAGRAM_BYTES - RTP_SRTP_TAG_RESERVE_BYTES;
inline constexpr size_t MAX_PARAM_SET_BYTES = 512;
inline constexpr size_t MAX_MID_BYTES = 16;

struct RtpHeaderConfig {
    uint8_t payloadType = 0;
    bool marker = false;
    uint16_t seq = 0;
    uint32_t timestamp = 0;
    uint32_t ssrc = 0;
    uint8_t twccExtId = 0;
    uint16_t twccSeq = 0;
    uint8_t playoutDelayExtId = 0;
    bool includePlayoutDelay = false;
    uint16_t playoutMin10ms = 0;
    uint16_t playoutMax10ms = 0;
    uint8_t midExtId = 0;
    std::string_view mid;
};

// Writes an RTP header with optional RFC 8285 1-byte extensions into `out`.
// Returns header bytes written, or 0 if `out` is too small.
// If `twccOffsetOut` is non-null and TWCC was written, stores the byte offset of the
// 2-byte big-endian transport-wide sequence number (0 otherwise).
size_t writeRtpHeader(const RtpHeaderConfig& header, std::span<uint8_t> out,
                      size_t* twccOffsetOut = nullptr) noexcept;

struct EmittedRtpPacket {
    std::span<const uint8_t> bytes;
    uint16_t rtpSeq = 0;
    uint16_t twccSeq = 0;
    size_t twccOffset = 0;
    bool marker = false;
};

class H264RtpPacketizer {
  public:
    struct Config {
        uint8_t payloadType = 96;
        uint32_t ssrc = 0;
        RtpExtensionIds extensions;
        std::string_view mid;
        size_t maxPacketBytes = RTP_MAX_PACKET_BYTES;
        uint16_t startSeq = 0;
        uint32_t startTimestamp = 0;
    };

    explicit H264RtpPacketizer(const Config& config) noexcept;

    uint32_t rtpTimestampFor(uint64_t captureUs) const noexcept;
    uint32_t packetsSent() const noexcept { return packetsSent_; }
    uint32_t octetsSent() const noexcept { return octetsSent_; }
    uint16_t nextSeq() const noexcept { return seq_; }

    // Packetizes one Annex B access unit into RTP packets using `scratch` (at least
    // `maxPacketBytes` bytes), invoking `emit(EmittedRtpPacket)` for each packet.
    // Prepends cached SPS and PPS before an IDR when the access unit omits them.
    // Returns number of RTP packets emitted.
    using EmitFn = void (*)(void* ctx, const EmittedRtpPacket& packet) noexcept;
    uint32_t packetize(std::span<const uint8_t> annexB, uint64_t captureUs, uint16_t& twccSeq,
                       std::span<uint8_t> scratch, EmitFn emit, void* ctx) noexcept;

  private:
    static constexpr size_t MAX_NALUS_PER_FRAME = 64;

    void emitNalUnit(std::span<const uint8_t> nal, uint32_t timestamp, bool isLastOfFrame,
                     uint16_t& twccSeq, std::span<uint8_t> scratch, EmitFn emit, void* ctx,
                     uint32_t& emitted) noexcept;
    std::string_view midView() const noexcept { return {mid_.data(), midLen_}; }

    uint8_t payloadType_;
    uint32_t ssrc_;
    RtpExtensionIds extensions_;
    std::array<char, MAX_MID_BYTES> mid_{};
    size_t midLen_ = 0;
    size_t maxPacketBytes_;
    uint16_t seq_;
    uint32_t baseTimestamp_;
    uint32_t packetsSent_ = 0;
    uint32_t octetsSent_ = 0;

    std::array<uint8_t, MAX_PARAM_SET_BYTES> sps_{};
    size_t spsLen_ = 0;
    std::array<uint8_t, MAX_PARAM_SET_BYTES> pps_{};
    size_t ppsLen_ = 0;
};

class OpusRtpPacketizer {
  public:
    // RFC 6716 CELT Fullband stereo single-frame silence matching negotiated ptime
    // (5 ms = 0xEC, 10 ms = 0xF4, 20 ms = 0xFC) and 60 ms mute fade-out packet count.
    static constexpr std::array<uint8_t, 3> silenceFrameForPtime(uint32_t ptimeMs) noexcept {
        if (ptimeMs <= 5U) return {0xECU, 0xFFU, 0xFEU};
        if (ptimeMs <= 10U) return {0xF4U, 0xFFU, 0xFEU};
        return {0xFCU, 0xFFU, 0xFEU};
    }

    static constexpr uint8_t silenceTailCountForPtime(uint32_t ptimeMs) noexcept {
        const uint32_t step = ptimeMs <= 5U ? 5U : (ptimeMs <= 10U ? 10U : 20U);
        return static_cast<uint8_t>((60U + step - 1U) / step);
    }

    struct Config {
        uint8_t payloadType = 111;
        uint32_t ssrc = 0;
        RtpExtensionIds extensions;
        std::string_view mid;
        uint32_t ptimeMs = 20;
        uint16_t startSeq = 0;
        uint32_t startTimestamp = 0;
    };

    explicit OpusRtpPacketizer(const Config& config) noexcept;

    uint32_t rtpTimestampFor(uint64_t captureUs) const noexcept;
    uint32_t packetsSent() const noexcept { return packetsSent_; }
    uint32_t octetsSent() const noexcept { return octetsSent_; }

    // Writes one Opus RTP packet into `out`. Returns packet length, or 0 on error.
    size_t packetize(std::span<const uint8_t> opus, uint64_t captureUs, bool startOfTalkspurt,
                     uint16_t& twccSeq, std::span<uint8_t> out,
                     uint16_t* rtpSeqOut = nullptr) noexcept;

  private:
    std::string_view midView() const noexcept { return {mid_.data(), midLen_}; }

    uint8_t payloadType_;
    uint32_t ssrc_;
    RtpExtensionIds extensions_;
    std::array<char, MAX_MID_BYTES> mid_{};
    size_t midLen_ = 0;
    uint32_t samplesPerPacket_;
    uint16_t seq_;
    uint32_t baseTimestamp_;
    uint32_t nextTimestamp_;
    bool started_ = false;
    uint32_t packetsSent_ = 0;
    uint32_t octetsSent_ = 0;
};

} // namespace satellite::cast
