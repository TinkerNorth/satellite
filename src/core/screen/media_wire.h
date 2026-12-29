// SPDX-License-Identifier: LGPL-3.0-or-later

// The media lane's bytes (docs/contract.md, "The media lane"). Pure: an encoder
// writes into the caller's buffer and returns the bytes written, 0 when they do
// not fit or the message breaks a rule; a decoder takes any bytes and either
// fills its message or refuses them. Nothing here allocates.
#pragma once

#include "core/screen/shard_plan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace satellite::screen {

inline constexpr size_t MEDIA_CLEAR_HEADER_BYTES = 12;
inline constexpr size_t MEDIA_TAG_BYTES = 16;
inline constexpr size_t MEDIA_OVERHEAD_BYTES = MEDIA_CLEAR_HEADER_BYTES + MEDIA_TAG_BYTES;
inline constexpr size_t MEDIA_DATAGRAM_MAX_BYTES = 1472;
inline constexpr size_t MEDIA_DATAGRAM_START_BYTES = 1200;
inline constexpr size_t MEDIA_INNER_MAX_BYTES = MEDIA_DATAGRAM_MAX_BYTES - MEDIA_OVERHEAD_BYTES;

inline constexpr size_t VIDEO_HEADER_BYTES = 32;
inline constexpr size_t AUDIO_HEADER_BYTES = 16;
inline constexpr size_t CURSOR_HEADER_BYTES = 12;
inline constexpr size_t CURSOR_SHAPE_HEADER_BYTES =
    6; // width(2) + height(2) + chunkIdx(1) + chunkTotal(1)
inline constexpr size_t PROBE_TOKEN_BYTES = 8;
inline constexpr size_t PROBE_MIN_BYTES = 4 + PROBE_TOKEN_BYTES;
inline constexpr size_t PONG_BYTES = 32;
inline constexpr size_t IDLE_BYTES = 12;
inline constexpr size_t END_BYTES = 4;
inline constexpr size_t PING_BYTES = 16;
inline constexpr size_t PROBE_ACK_BYTES = 6 + PROBE_TOKEN_BYTES;
inline constexpr size_t REPORT_FIXED_BYTES = 40;
inline constexpr size_t REPORT_TIMING_BYTES = 12;
inline constexpr size_t REPORT_GAP_BYTES = 4;
inline constexpr size_t REPORT_MAX_TIMINGS = 4;
inline constexpr size_t REPORT_MAX_NEEDED = MAX_BLOCKS;
inline constexpr size_t REPORT_MAX_BYTES = REPORT_FIXED_BYTES +
                                           REPORT_MAX_TIMINGS * REPORT_TIMING_BYTES +
                                           REPORT_GAP_BYTES + REPORT_MAX_NEEDED;

// Native media-lane stream IDs always carry the top two bits set (0xC0000000..0xFFFFFFFF),
// so their first big-endian wire byte is 192..255 and never collides with RFC 7983
// STUN (0..3), DTLS (20..63), or RTP/RTCP (128..191) sharing the same UDP port.
inline constexpr uint32_t NATIVE_STREAM_ID_MASK = 0xC0000000U;
constexpr uint32_t nativeStreamId(uint32_t raw) noexcept { return raw | NATIVE_STREAM_ID_MASK; }
constexpr bool isNativeStreamId(uint32_t id) noexcept {
    return (id & NATIVE_STREAM_ID_MASK) == NATIVE_STREAM_ID_MASK;
}

static_assert(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES + SHARD_LIMIT_START ==
              MEDIA_DATAGRAM_START_BYTES);
static_assert(MEDIA_OVERHEAD_BYTES + VIDEO_HEADER_BYTES + SHARD_LIMIT_PROBED ==
              MEDIA_DATAGRAM_MAX_BYTES);

enum class MediaKind : uint8_t {
    Unknown = 0x00,
    Video = 0x01,
    Audio = 0x02,
    Probe = 0x03,
    Pong = 0x04,
    Idle = 0x05,
    End = 0x06,
    Cursor = 0x07,
    Ping = 0x81,
    Report = 0x82,
    ProbeAck = 0x83,
};

inline constexpr uint8_t VIDEO_FLAG_KEYFRAME = 0x01;
inline constexpr uint8_t VIDEO_FLAG_REPAIR = 0x02;
inline constexpr uint8_t VIDEO_FLAG_HDR10 = 0x04;
inline constexpr uint8_t VIDEO_FLAG_CHROMA_444 = 0x08;
inline constexpr uint8_t VIDEO_FLAG_FEC_GF16 = 0x10;
inline constexpr uint8_t VIDEO_FLAG_INTRA_ONLY = 0x20;
inline constexpr uint8_t AUDIO_FLAG_REDUNDANT = 0x01;
inline constexpr uint8_t AUDIO_FLAG_PCM16 = 0x02;
// Bits 2..3 (0x0C) carry the active audio channel count on the UDP media lane:
//   0b00 = legacy / unspecified, 0b01 = 2.0 stereo, 0b10 = 5.1, 0b11 = 7.1.
inline constexpr uint8_t AUDIO_FLAG_CH_SHIFT = 2U;
inline constexpr uint8_t AUDIO_FLAG_CH_MASK = 0x0CU;

constexpr uint8_t encodeAudioChannelFlags(uint8_t channels) noexcept {
    if (channels >= 8U) return static_cast<uint8_t>(3U << AUDIO_FLAG_CH_SHIFT);
    if (channels >= 6U) return static_cast<uint8_t>(2U << AUDIO_FLAG_CH_SHIFT);
    if (channels >= 1U) return static_cast<uint8_t>(1U << AUDIO_FLAG_CH_SHIFT);
    return 0U;
}

// Returns 0 for legacy packets (bits 2..3 == 0), else 2, 6, or 8.
constexpr uint8_t decodeAudioChannelFlags(uint8_t flags) noexcept {
    switch ((static_cast<uint32_t>(flags) & AUDIO_FLAG_CH_MASK) >> AUDIO_FLAG_CH_SHIFT) {
    case 1U:
        return 2U;
    case 2U:
        return 6U;
    case 3U:
        return 8U;
    default:
        return 0U;
    }
}
inline constexpr uint8_t CURSOR_FLAG_VISIBLE = 0x01;
inline constexpr uint8_t CURSOR_FLAG_HAS_SHAPE = 0x02;
inline constexpr uint8_t CURSOR_FLAG_STANDARD_SHAPE = 0x04;
// Convert host microsecond timing into 10 us wire units (0 = unmeasured, 65535 = saturated).
constexpr uint16_t encodeTiming10us(uint32_t us) noexcept {
    if (us == 0U) return 0U;
    const uint32_t units = us / 10U;
    if (units == 0U) return 1U;
    return units >= UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(units);
}
inline constexpr uint8_t REPORT_FLAG_GAP = 0x01;
inline constexpr uint8_t REPORT_FLAG_NEED_KEYFRAME = 0x02;
inline constexpr uint8_t REPORT_FLAG_BEHIND = 0x04;
// holdUs, maxLossRun, pipelineUs, decode10us and spanUs stop here: "at least this much".
inline constexpr uint16_t REPORT_FIELD_SATURATED = UINT16_MAX;
inline constexpr uint8_t IDLE_STATE_UNCHANGED = 0;
inline constexpr uint8_t IDLE_STATE_BLOCKED = 1;

// The two AEADs of the lane, as `stream.aead` names them.
enum class MediaCipher : uint8_t { ChaCha20Poly1305, Aes256Gcm };
const char* mediaCipherName(MediaCipher cipher) noexcept;

// The order and the numbers are the wire's; `None` is not one of them.
enum class EndReason : uint8_t {
    None = 0,
    AppExited = 1,
    LaunchFailed = 2,
    Closed = 3,
    Stopped = 4,
    TakenOver = 5,
    DisabledByHost = 6,
    CaptureFailed = 7,
    EncoderFailed = 8,
    ViewerLost = 9,
    SessionClosed = 10,
    Shutdown = 11,
    Restarted = 12,
    ViewerFailed = 13,
    AdminStopped = 14,
};

// The string the state's `ended.reason` carries; "" for None.
const char* endReasonName(EndReason reason) noexcept;

struct ClearHeader {
    uint32_t streamId = 0;
    uint64_t packetNumber = 0;
};

struct VideoHeader {
    uint8_t flags = 0;
    uint16_t capture10us = 0; // host capture + GPU convert/wait in 10 us units (0 = unmeasured)
    uint32_t frame = 0;
    uint32_t refFrame = 0;
    uint32_t frameBytes = 0;
    uint16_t dataShards = 0;
    uint16_t parityShards = 0;
    uint16_t shard = 0;
    uint16_t encode10us = 0; // host encode duration in 10 us units (0 = unmeasured)
    uint32_t sendTimeUs = 0;
    uint32_t captureAgeUs = 0;
};

struct CursorHeader {
    uint8_t flags = 0;
    uint16_t shapeGen = 0;
    int16_t x = 0;
    int16_t y = 0;
    uint16_t hotspotX = 0;
    uint16_t hotspotY = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t chunkIdx = 0;
    uint8_t chunkTotal = 0;
    uint8_t standardShapeId = 0; // valid when CURSOR_FLAG_STANDARD_SHAPE is set and HAS_SHAPE == 0
};

struct CursorMessage {
    CursorHeader header;
    std::span<const uint8_t> shapeChunk;
};

struct VideoMessage {
    VideoHeader header;
    ShardPlan plan;
    std::span<const uint8_t> shard;
};

struct AudioHeader {
    uint32_t seq = 0;
    uint32_t sendTimeUs = 0;
    uint32_t captureAgeUs = 0;
    uint8_t flags = 0;
};

struct AudioMessage {
    AudioHeader header;
    std::span<const uint8_t> primary;
    std::span<const uint8_t> previous; // empty without REDUNDANT
};

// What proves that a datagram reached the address it was sent to: only who opened
// the PROBE can say it.
using ProbeToken = std::array<uint8_t, PROBE_TOKEN_BYTES>;

struct ProbeMessage {
    uint16_t probeId = 0;
    ProbeToken token{};
};

struct PongMessage {
    uint32_t seq = 0;
    uint64_t clientTimeUs = 0;
    uint64_t hostReceiveUs = 0;
    uint64_t hostSendUs = 0;
};

struct IdleMessage {
    uint8_t state = IDLE_STATE_UNCHANGED;
    uint32_t newestFrame = 0;
    uint32_t sendTimeUs = 0;
};

struct EndMessage {
    uint8_t reason = 0;
};

struct PingMessage {
    uint32_t seq = 0;
    uint64_t clientTimeUs = 0;
};

struct ProbeAckMessage {
    uint16_t probeId = 0;
    uint16_t datagramBytes = 0;
    ProbeToken token{}; // of the PROBE it answers
};

struct FrameTiming {
    uint32_t frame = 0;
    uint32_t firstArrivalUs = 0;
    uint16_t spanUs = 0;
    uint16_t packets = 0;
};

struct ReportMessage {
    bool gap = false;
    bool needKeyframe = false;
    bool behind = false; // frames wait in the viewer's decoder
    uint8_t timingCount = 0;
    uint8_t neededCount = 0;
    uint32_t ackFrame = 0;
    uint32_t ackMask = 0;
    uint32_t highestFrame = 0;
    uint32_t highestPacket = 0;
    uint32_t receivedPackets = 0;
    uint32_t echoSendTimeUs = 0;
    uint32_t echoArrivalUs = 0; // on the client's stream clock
    uint16_t holdUs = 0;
    uint16_t maxLossRun = 0;
    uint16_t pipelineUs = 0;
    uint16_t decode10us = 0; // of one picture, in units of 10 us; 0 when not measured
    std::array<FrameTiming, REPORT_MAX_TIMINGS> timing{};
    uint32_t gapFrame = 0;
    std::array<uint8_t, REPORT_MAX_NEEDED> needed{};
};

// False when `out` is shorter than the header.
bool encodeClearHeader(const ClearHeader& header, std::span<uint8_t> out) noexcept;
// Refuses what cannot be a datagram of the lane: one with no room for a kind
// between the header and the tag, or one longer than the lane ever sends.
std::optional<ClearHeader> decodeClearHeader(std::span<const uint8_t> datagram) noexcept;

MediaKind mediaKindOf(std::span<const uint8_t> inner) noexcept;

// The header alone, for a sender that writes the shard into the datagram itself.
size_t encodeVideoHeader(const VideoHeader& header, std::span<uint8_t> out) noexcept;
std::optional<VideoMessage> decodeVideo(std::span<const uint8_t> inner) noexcept;

// REDUNDANT is set when `previous` holds a packet.
size_t encodeAudio(const AudioHeader& header, std::span<const uint8_t> primary,
                   std::span<const uint8_t> previous, std::span<uint8_t> out) noexcept;
std::optional<AudioMessage> decodeAudio(std::span<const uint8_t> inner) noexcept;

// `innerBytes` is the padded length; the datagram is that and the overhead.
size_t encodeProbe(const ProbeMessage& probe, size_t innerBytes, std::span<uint8_t> out) noexcept;
std::optional<ProbeMessage> decodeProbe(std::span<const uint8_t> inner) noexcept;

size_t encodePong(const PongMessage& pong, std::span<uint8_t> out) noexcept;
std::optional<PongMessage> decodePong(std::span<const uint8_t> inner) noexcept;

size_t encodeIdle(const IdleMessage& idle, std::span<uint8_t> out) noexcept;
std::optional<IdleMessage> decodeIdle(std::span<const uint8_t> inner) noexcept;

size_t encodeEnd(const EndMessage& end, std::span<uint8_t> out) noexcept;
std::optional<EndMessage> decodeEnd(std::span<const uint8_t> inner) noexcept;

// Optional hardware cursor message (0x07), sent only when viewer.cursor == true.
size_t encodeCursor(const CursorHeader& header, std::span<const uint8_t> shapeChunk,
                    std::span<uint8_t> out) noexcept;
std::optional<CursorMessage> decodeCursor(std::span<const uint8_t> inner) noexcept;

size_t encodePing(const PingMessage& ping, std::span<uint8_t> out) noexcept;
std::optional<PingMessage> decodePing(std::span<const uint8_t> inner) noexcept;

size_t encodeProbeAck(const ProbeAckMessage& ack, std::span<uint8_t> out) noexcept;
std::optional<ProbeAckMessage> decodeProbeAck(std::span<const uint8_t> inner) noexcept;

size_t encodeReport(const ReportMessage& report, std::span<uint8_t> out) noexcept;
std::optional<ReportMessage> decodeReport(std::span<const uint8_t> inner) noexcept;

} // namespace satellite::screen
