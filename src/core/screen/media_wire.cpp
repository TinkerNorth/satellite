// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/media_wire.h"

#include "core/bits.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr std::ptrdiff_t PROBE_TOKEN_AT = 4;
constexpr std::ptrdiff_t PROBE_ACK_TOKEN_AT = 6;

bool isKind(std::span<const uint8_t> inner, MediaKind kind, size_t minBytes) noexcept {
    return inner.size() >= minBytes && inner[0] == static_cast<uint8_t>(kind);
}

// Zeroes the fixed part, so every reserved byte is 0 without being named.
bool begin(std::span<uint8_t> out, MediaKind kind, size_t bytes) noexcept {
    if (out.size() < bytes) return false;
    std::fill_n(out.begin(), bytes, uint8_t{0});
    out[0] = static_cast<uint8_t>(kind);
    return true;
}

size_t reportBytes(const ReportMessage& report) noexcept {
    const size_t gapBytes = report.gap ? REPORT_GAP_BYTES + report.neededCount : 0;
    return REPORT_FIXED_BYTES + report.timingCount * REPORT_TIMING_BYTES + gapBytes;
}

bool reportCountsValid(const ReportMessage& report) noexcept {
    return report.timingCount <= REPORT_MAX_TIMINGS && report.neededCount <= REPORT_MAX_NEEDED &&
           (report.gap || report.neededCount == 0);
}

// The length a shard index calls for, or 0 when the frame has no such shard.
uint32_t shardBytesFor(const ShardPlan& plan, uint32_t shard) noexcept {
    if (shard < plan.dataShards) return plan.bytesOf(shard);
    const bool rowExists = plan.rowOf(shard) < plan.blockParityRows(plan.blockOf(shard));
    return rowExists ? plan.shardBytes : 0;
}

} // namespace

const char* mediaCipherName(MediaCipher cipher) noexcept {
    switch (cipher) {
    case MediaCipher::ChaCha20Poly1305:
        return "chacha20poly1305";
    case MediaCipher::Aes256Gcm:
        return "aes256gcm";
    }
    return "";
}

const char* endReasonName(EndReason reason) noexcept {
    switch (reason) {
    case EndReason::None:
        return "";
    case EndReason::AppExited:
        return "appExited";
    case EndReason::LaunchFailed:
        return "launchFailed";
    case EndReason::Closed:
        return "closed";
    case EndReason::Stopped:
        return "stopped";
    case EndReason::TakenOver:
        return "takenOver";
    case EndReason::DisabledByHost:
        return "disabledByHost";
    case EndReason::CaptureFailed:
        return "captureFailed";
    case EndReason::EncoderFailed:
        return "encoderFailed";
    case EndReason::ViewerLost:
        return "viewerLost";
    case EndReason::SessionClosed:
        return "sessionClosed";
    case EndReason::Shutdown:
        return "shutdown";
    case EndReason::Restarted:
        return "restarted";
    case EndReason::ViewerFailed:
        return "viewerFailed";
    case EndReason::AdminStopped:
        return "adminStopped";
    }
    return "";
}

bool encodeClearHeader(const ClearHeader& header, std::span<uint8_t> out) noexcept {
    if (out.size() < MEDIA_CLEAR_HEADER_BYTES) return false;
    bits::storeBe32(out.data(), header.streamId);
    bits::storeBe64(out.data() + 4, header.packetNumber);
    return true;
}

std::optional<ClearHeader> decodeClearHeader(std::span<const uint8_t> datagram) noexcept {
    if (datagram.size() <= MEDIA_OVERHEAD_BYTES) return std::nullopt;
    if (datagram.size() > MEDIA_DATAGRAM_MAX_BYTES) return std::nullopt;
    return ClearHeader{bits::loadBe32(datagram.data()), bits::loadBe64(datagram.data() + 4)};
}

MediaKind mediaKindOf(std::span<const uint8_t> inner) noexcept {
    if (inner.empty()) return MediaKind::Unknown;
    for (const MediaKind kind :
         {MediaKind::Video, MediaKind::Audio, MediaKind::Probe, MediaKind::Pong, MediaKind::Idle,
          MediaKind::End, MediaKind::Cursor, MediaKind::Ping, MediaKind::Report,
          MediaKind::ProbeAck}) {
        if (inner[0] == static_cast<uint8_t>(kind)) return kind;
    }
    return MediaKind::Unknown;
}

size_t encodeVideoHeader(const VideoHeader& header, std::span<uint8_t> out) noexcept {
    if (!begin(out, MediaKind::Video, VIDEO_HEADER_BYTES)) return 0;
    uint8_t* p = out.data();
    p[1] = header.flags;
    bits::storeBe16(p + 2, header.capture10us);
    bits::storeBe32(p + 4, header.frame);
    bits::storeBe32(p + 8, header.refFrame);
    bits::storeBe32(p + 12, header.frameBytes);
    bits::storeBe16(p + 16, header.dataShards);
    bits::storeBe16(p + 18, header.parityShards);
    bits::storeBe16(p + 20, header.shard);
    bits::storeBe16(p + 22, header.encode10us);
    bits::storeBe32(p + 24, header.sendTimeUs);
    bits::storeBe32(p + 28, header.captureAgeUs);
    return VIDEO_HEADER_BYTES;
}

std::optional<VideoMessage> decodeVideo(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Video, VIDEO_HEADER_BYTES)) return std::nullopt;
    const uint8_t* p = inner.data();
    VideoMessage out;
    out.header.flags = p[1];
    out.header.capture10us = bits::loadBe16(p + 2);
    out.header.frame = bits::loadBe32(p + 4);
    out.header.refFrame = bits::loadBe32(p + 8);
    out.header.frameBytes = bits::loadBe32(p + 12);
    out.header.dataShards = bits::loadBe16(p + 16);
    out.header.parityShards = bits::loadBe16(p + 18);
    out.header.shard = bits::loadBe16(p + 20);
    out.header.encode10us = bits::loadBe16(p + 22);
    out.header.sendTimeUs = bits::loadBe32(p + 24);
    out.header.captureAgeUs = bits::loadBe32(p + 28);
    out.shard = inner.subspan(VIDEO_HEADER_BYTES);
    out.plan = planFromHeader(out.header.frameBytes, out.header.dataShards);
    if (!out.plan.valid() || out.header.frame == 0) return std::nullopt;
    const uint32_t expected = shardBytesFor(out.plan, out.header.shard);
    if (expected == 0 || out.shard.size() != expected) return std::nullopt;
    return out;
}

size_t encodeAudio(const AudioHeader& header, std::span<const uint8_t> primary,
                   std::span<const uint8_t> previous, std::span<uint8_t> out) noexcept {
    const size_t bytes = AUDIO_HEADER_BYTES + primary.size() + previous.size();
    if (primary.empty() || bytes > MEDIA_INNER_MAX_BYTES || out.size() < bytes) return 0;
    if (!begin(out, MediaKind::Audio, AUDIO_HEADER_BYTES)) return 0;
    uint8_t* p = out.data();
    const uint32_t extraFlags = bits::u32(header.flags) & ~bits::u32(AUDIO_FLAG_REDUNDANT);
    p[1] = bits::lowByte(extraFlags | (previous.empty() ? 0U : bits::u32(AUDIO_FLAG_REDUNDANT)));
    bits::storeBe16(p + 2, static_cast<uint16_t>(primary.size()));
    bits::storeBe32(p + 4, header.seq);
    bits::storeBe32(p + 8, header.sendTimeUs);
    bits::storeBe32(p + 12, header.captureAgeUs);
    std::copy(primary.begin(), primary.end(), out.begin() + AUDIO_HEADER_BYTES);
    std::copy(previous.begin(), previous.end(),
              out.begin() + static_cast<std::ptrdiff_t>(AUDIO_HEADER_BYTES + primary.size()));
    return bytes;
}

std::optional<AudioMessage> decodeAudio(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Audio, AUDIO_HEADER_BYTES)) return std::nullopt;
    const uint8_t* p = inner.data();
    const std::span<const uint8_t> packets = inner.subspan(AUDIO_HEADER_BYTES);
    const size_t primaryBytes = bits::loadBe16(p + 2);
    if (primaryBytes == 0 || primaryBytes > packets.size()) return std::nullopt;
    AudioMessage out;
    out.header.flags = p[1];
    out.header.seq = bits::loadBe32(p + 4);
    out.header.sendTimeUs = bits::loadBe32(p + 8);
    out.header.captureAgeUs = bits::loadBe32(p + 12);
    out.primary = packets.first(primaryBytes);
    const bool redundant = (bits::u32(p[1]) & AUDIO_FLAG_REDUNDANT) != 0;
    if (redundant) out.previous = packets.subspan(primaryBytes);
    return out;
}

size_t encodeProbe(const ProbeMessage& probe, size_t innerBytes, std::span<uint8_t> out) noexcept {
    if (innerBytes < PROBE_MIN_BYTES || innerBytes > MEDIA_INNER_MAX_BYTES) return 0;
    if (!begin(out, MediaKind::Probe, innerBytes)) return 0;
    bits::storeBe16(out.data() + 2, probe.probeId);
    std::copy(probe.token.begin(), probe.token.end(), out.begin() + PROBE_TOKEN_AT);
    return innerBytes;
}

std::optional<ProbeMessage> decodeProbe(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Probe, PROBE_MIN_BYTES)) return std::nullopt;
    ProbeMessage out;
    out.probeId = bits::loadBe16(inner.data() + 2);
    std::copy_n(inner.begin() + PROBE_TOKEN_AT, PROBE_TOKEN_BYTES, out.token.begin());
    return out;
}

size_t encodePong(const PongMessage& pong, std::span<uint8_t> out) noexcept {
    if (!begin(out, MediaKind::Pong, PONG_BYTES)) return 0;
    bits::storeBe32(out.data() + 4, pong.seq);
    bits::storeBe64(out.data() + 8, pong.clientTimeUs);
    bits::storeBe64(out.data() + 16, pong.hostReceiveUs);
    bits::storeBe64(out.data() + 24, pong.hostSendUs);
    return PONG_BYTES;
}

std::optional<PongMessage> decodePong(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Pong, PONG_BYTES)) return std::nullopt;
    const uint8_t* p = inner.data();
    return PongMessage{bits::loadBe32(p + 4), bits::loadBe64(p + 8), bits::loadBe64(p + 16),
                       bits::loadBe64(p + 24)};
}

size_t encodeIdle(const IdleMessage& idle, std::span<uint8_t> out) noexcept {
    if (!begin(out, MediaKind::Idle, IDLE_BYTES)) return 0;
    out[1] = idle.state;
    bits::storeBe32(out.data() + 4, idle.newestFrame);
    bits::storeBe32(out.data() + 8, idle.sendTimeUs);
    return IDLE_BYTES;
}

std::optional<IdleMessage> decodeIdle(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Idle, IDLE_BYTES)) return std::nullopt;
    const uint8_t* p = inner.data();
    return IdleMessage{p[1], bits::loadBe32(p + 4), bits::loadBe32(p + 8)};
}

size_t encodeEnd(const EndMessage& end, std::span<uint8_t> out) noexcept {
    if (!begin(out, MediaKind::End, END_BYTES)) return 0;
    out[1] = end.reason;
    return END_BYTES;
}

std::optional<EndMessage> decodeEnd(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::End, END_BYTES)) return std::nullopt;
    return EndMessage{inner[1]};
}

size_t encodeCursor(const CursorHeader& header, std::span<const uint8_t> shapeChunk,
                    std::span<uint8_t> out) noexcept {
    const bool hasShape = !shapeChunk.empty() ||
                          bits::anySet(bits::u32(header.flags), bits::u32(CURSOR_FLAG_HAS_SHAPE));
    const bool hasStdShape =
        !hasShape && bits::anySet(bits::u32(header.flags), bits::u32(CURSOR_FLAG_STANDARD_SHAPE));
    const size_t extraBytes =
        hasShape ? (CURSOR_SHAPE_HEADER_BYTES + shapeChunk.size()) : (hasStdShape ? 1U : 0U);
    const size_t totalBytes = CURSOR_HEADER_BYTES + extraBytes;
    if (totalBytes > MEDIA_INNER_MAX_BYTES || out.size() < totalBytes) return 0;
    if (hasShape && (header.chunkTotal == 0U || header.chunkIdx >= header.chunkTotal)) return 0;
    if (!begin(out, MediaKind::Cursor, totalBytes)) return 0;

    uint8_t* p = out.data();
    uint32_t flags = bits::u32(header.flags);
    if (hasShape) {
        flags |= bits::u32(CURSOR_FLAG_HAS_SHAPE);
        flags &= ~bits::u32(CURSOR_FLAG_STANDARD_SHAPE);
    } else {
        flags &= ~bits::u32(CURSOR_FLAG_HAS_SHAPE);
    }
    p[1] = bits::lowByte(flags);
    bits::storeBe16(p + 2, header.shapeGen);
    bits::storeBe16(p + 4, bits::asUint16(header.x));
    bits::storeBe16(p + 6, bits::asUint16(header.y));
    bits::storeBe16(p + 8, header.hotspotX);
    bits::storeBe16(p + 10, header.hotspotY);
    if (hasShape) {
        bits::storeBe16(p + 12, header.width);
        bits::storeBe16(p + 14, header.height);
        p[16] = header.chunkIdx;
        p[17] = header.chunkTotal;
        if (!shapeChunk.empty()) {
            std::copy(shapeChunk.begin(), shapeChunk.end(),
                      out.begin() + static_cast<std::ptrdiff_t>(CURSOR_HEADER_BYTES +
                                                                CURSOR_SHAPE_HEADER_BYTES));
        }
    } else if (hasStdShape) {
        p[12] = header.standardShapeId;
    }
    return totalBytes;
}

std::optional<CursorMessage> decodeCursor(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Cursor, CURSOR_HEADER_BYTES)) return std::nullopt;
    const uint8_t* p = inner.data();
    CursorMessage out;
    out.header.flags = p[1];
    out.header.shapeGen = bits::loadBe16(p + 2);
    out.header.x = bits::asInt16(bits::loadBe16(p + 4));
    out.header.y = bits::asInt16(bits::loadBe16(p + 6));
    out.header.hotspotX = bits::loadBe16(p + 8);
    out.header.hotspotY = bits::loadBe16(p + 10);

    const bool hasShape =
        bits::anySet(bits::u32(out.header.flags), bits::u32(CURSOR_FLAG_HAS_SHAPE));
    const bool hasStdShape = !hasShape && bits::anySet(bits::u32(out.header.flags),
                                                       bits::u32(CURSOR_FLAG_STANDARD_SHAPE));
    if (hasShape) {
        if (inner.size() < CURSOR_HEADER_BYTES + CURSOR_SHAPE_HEADER_BYTES) return std::nullopt;
        out.header.width = bits::loadBe16(p + 12);
        out.header.height = bits::loadBe16(p + 14);
        out.header.chunkIdx = p[16];
        out.header.chunkTotal = p[17];
        if (out.header.chunkTotal == 0U || out.header.chunkIdx >= out.header.chunkTotal) {
            return std::nullopt;
        }
        out.shapeChunk = inner.subspan(CURSOR_HEADER_BYTES + CURSOR_SHAPE_HEADER_BYTES);
    } else if (hasStdShape) {
        if (inner.size() < CURSOR_HEADER_BYTES + 1U) return std::nullopt;
        out.header.standardShapeId = p[12];
    }
    return out;
}

size_t encodePing(const PingMessage& ping, std::span<uint8_t> out) noexcept {
    if (!begin(out, MediaKind::Ping, PING_BYTES)) return 0;
    bits::storeBe32(out.data() + 4, ping.seq);
    bits::storeBe64(out.data() + 8, ping.clientTimeUs);
    return PING_BYTES;
}

std::optional<PingMessage> decodePing(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Ping, PING_BYTES)) return std::nullopt;
    return PingMessage{bits::loadBe32(inner.data() + 4), bits::loadBe64(inner.data() + 8)};
}

size_t encodeProbeAck(const ProbeAckMessage& ack, std::span<uint8_t> out) noexcept {
    if (!begin(out, MediaKind::ProbeAck, PROBE_ACK_BYTES)) return 0;
    bits::storeBe16(out.data() + 2, ack.probeId);
    bits::storeBe16(out.data() + 4, ack.datagramBytes);
    std::copy(ack.token.begin(), ack.token.end(), out.begin() + PROBE_ACK_TOKEN_AT);
    return PROBE_ACK_BYTES;
}

std::optional<ProbeAckMessage> decodeProbeAck(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::ProbeAck, PROBE_ACK_BYTES)) return std::nullopt;
    ProbeAckMessage out;
    out.probeId = bits::loadBe16(inner.data() + 2);
    out.datagramBytes = bits::loadBe16(inner.data() + 4);
    std::copy_n(inner.begin() + PROBE_ACK_TOKEN_AT, PROBE_TOKEN_BYTES, out.token.begin());
    return out;
}

size_t encodeReport(const ReportMessage& report, std::span<uint8_t> out) noexcept {
    if (!reportCountsValid(report)) return 0;
    const size_t bytes = reportBytes(report);
    if (!begin(out, MediaKind::Report, bytes)) return 0;
    uint8_t* p = out.data();
    p[1] = bits::lowByte((report.gap ? bits::u32(REPORT_FLAG_GAP) : 0U) |
                         (report.needKeyframe ? bits::u32(REPORT_FLAG_NEED_KEYFRAME) : 0U) |
                         (report.behind ? bits::u32(REPORT_FLAG_BEHIND) : 0U));
    p[2] = report.timingCount;
    p[3] = report.neededCount;
    bits::storeBe32(p + 4, report.ackFrame);
    bits::storeBe32(p + 8, report.ackMask);
    bits::storeBe32(p + 12, report.highestFrame);
    bits::storeBe32(p + 16, report.highestPacket);
    bits::storeBe32(p + 20, report.receivedPackets);
    bits::storeBe32(p + 24, report.echoSendTimeUs);
    bits::storeBe32(p + 28, report.echoArrivalUs);
    bits::storeBe16(p + 32, report.holdUs);
    bits::storeBe16(p + 34, report.maxLossRun);
    bits::storeBe16(p + 36, report.pipelineUs);
    bits::storeBe16(p + 38, report.decode10us);
    p += REPORT_FIXED_BYTES;
    for (size_t i = 0; i < report.timingCount; i++, p += REPORT_TIMING_BYTES) {
        bits::storeBe32(p, report.timing[i].frame);
        bits::storeBe32(p + 4, report.timing[i].firstArrivalUs);
        bits::storeBe16(p + 8, report.timing[i].spanUs);
        bits::storeBe16(p + 10, report.timing[i].packets);
    }
    if (report.gap) {
        bits::storeBe32(p, report.gapFrame);
        std::copy_n(report.needed.begin(), report.neededCount, p + REPORT_GAP_BYTES);
    }
    return bytes;
}

std::optional<ReportMessage> decodeReport(std::span<const uint8_t> inner) noexcept {
    if (!isKind(inner, MediaKind::Report, REPORT_FIXED_BYTES)) return std::nullopt;
    const uint8_t* p = inner.data();
    ReportMessage out;
    out.gap = (bits::u32(p[1]) & REPORT_FLAG_GAP) != 0;
    out.needKeyframe = (bits::u32(p[1]) & REPORT_FLAG_NEED_KEYFRAME) != 0;
    out.behind = (bits::u32(p[1]) & REPORT_FLAG_BEHIND) != 0;
    out.timingCount = p[2];
    out.neededCount = p[3];
    if (!reportCountsValid(out) || inner.size() < reportBytes(out)) return std::nullopt;
    out.ackFrame = bits::loadBe32(p + 4);
    out.ackMask = bits::loadBe32(p + 8);
    out.highestFrame = bits::loadBe32(p + 12);
    out.highestPacket = bits::loadBe32(p + 16);
    out.receivedPackets = bits::loadBe32(p + 20);
    out.echoSendTimeUs = bits::loadBe32(p + 24);
    out.echoArrivalUs = bits::loadBe32(p + 28);
    out.holdUs = bits::loadBe16(p + 32);
    out.maxLossRun = bits::loadBe16(p + 34);
    out.pipelineUs = bits::loadBe16(p + 36);
    out.decode10us = bits::loadBe16(p + 38);
    p += REPORT_FIXED_BYTES;
    for (size_t i = 0; i < out.timingCount; i++, p += REPORT_TIMING_BYTES) {
        out.timing[i] = {bits::loadBe32(p), bits::loadBe32(p + 4), bits::loadBe16(p + 8),
                         bits::loadBe16(p + 10)};
    }
    if (out.gap) {
        out.gapFrame = bits::loadBe32(p);
        std::copy_n(p + REPORT_GAP_BYTES, out.neededCount, out.needed.begin());
    }
    return out;
}

} // namespace satellite::screen
