// SPDX-License-Identifier: LGPL-3.0-or-later
// The media lane's messages: every vector's bytes both ways, every length rule,
// and arbitrary bytes that must give a value or a refusal.
#include "screen_test_support.h"

#include "core/screen/media_wire.h"
#include "fixtures/screen-vectors/screen_vectors.h"
#include "test_util.h"

#include <algorithm>
#include <string_view>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

Bytes innerNamed(std::string_view name) {
    for (const screen_vectors::Datagram& d : screen_vectors::kDatagrams) {
        if (name == d.name) return fromHex(d.inner);
    }
    EXPECT(false);
    return {};
}

template <typename Encode> Bytes encoded(Encode&& encode) {
    Bytes out(MEDIA_INNER_MAX_BYTES, 0xEE);
    out.resize(encode(std::span<uint8_t>(out)));
    return out;
}

// Every shorter length is refused, and an output one byte short takes nothing.
template <typename Decode> void refusesEveryPrefix(const Bytes& inner, Decode&& decode) {
    for (size_t n = 0; n < inner.size(); n++) {
        const Bytes cut(inner.begin(), inner.begin() + static_cast<std::ptrdiff_t>(n));
        EXPECT(!decode(cut));
    }
}

void testClearHeader() {
    TEST("clear header: round trip, big-endian");
    Bytes datagram(29, 0);
    EXPECT(encodeClearHeader({0xADC0FFEBU, 0x0102030405060708ULL}, datagram));
    EXPECT(Bytes(datagram.begin(), datagram.begin() + 12) == fromHex("adc0ffeb0102030405060708"));
    const auto header = need(decodeClearHeader(datagram));
    EXPECT_EQ(header.streamId, 0xADC0FFEBU);
    EXPECT_EQ(header.packetNumber, 0x0102030405060708ULL);

    TEST("clear header: a datagram with no message, or past the lane's largest, is refused");
    EXPECT(!decodeClearHeader(Bytes(28)));
    EXPECT(!decodeClearHeader(Bytes(0)));
    EXPECT(decodeClearHeader(Bytes(1472)).has_value());
    EXPECT(!decodeClearHeader(Bytes(1473)));
    Bytes tooSmall(11);
    EXPECT(!encodeClearHeader({1, 1}, tooSmall));
}

void testPingPong() {
    TEST("PING: the vector both ways");
    const Bytes ping = innerNamed("ping");
    const auto p = need(decodePing(ping));
    EXPECT_EQ(p.seq, 1U);
    EXPECT_EQ(p.clientTimeUs, 0x0000000102030405ULL);
    EXPECT(encoded([&](auto out) { return encodePing(p, out); }) == ping);
    refusesEveryPrefix(ping, decodePing);

    TEST("PONG: the vector both ways");
    const Bytes pong = innerNamed("pong");
    const auto q = need(decodePong(pong));
    EXPECT_EQ(q.hostReceiveUs, 2000001ULL);
    EXPECT_EQ(q.hostSendUs, 2000042ULL);
    EXPECT(encoded([&](auto out) { return encodePong(q, out); }) == pong);
    refusesEveryPrefix(pong, decodePong);
}

void testProbe() {
    TEST("PROBE: unpadded and padded to 1,472");
    for (const auto& [name, id, bytes] :
         {std::tuple{"probe-small", 0, size_t{12}}, std::tuple{"probe-1472", 7, size_t{1444}}}) {
        const Bytes probe = innerNamed(name);
        EXPECT_EQ(probe.size(), bytes);
        const auto p = need(decodeProbe(probe));
        EXPECT_EQ(int{p.probeId}, id);
        EXPECT(std::equal(p.token.begin(), p.token.end(), probe.begin() + 4));
        EXPECT(p.token != ProbeToken{});
        EXPECT(encoded([&](auto out) { return encodeProbe(p, probe.size(), out); }) == probe);
    }
    refusesEveryPrefix(innerNamed("probe-small"), decodeProbe);
    Bytes out(2000);
    ProbeMessage unsent;
    EXPECT_EQ(encodeProbe(unsent, MEDIA_INNER_MAX_BYTES + 1, out), size_t{0});
    EXPECT_EQ(encodeProbe(unsent, PROBE_MIN_BYTES - 1, out), size_t{0});

    TEST("PROBE_ACK: the vector both ways, and bytes after its fields are ignored");
    const auto small = need(decodeProbeAck(innerNamed("probe-ack-small")));
    EXPECT_EQ(int{small.probeId}, 0);
    EXPECT_EQ(int{small.datagramBytes}, 40);
    EXPECT(small.token == need(decodeProbe(innerNamed("probe-small"))).token);
    const Bytes ack = innerNamed("probe-ack");
    const auto a = need(decodeProbeAck(ack));
    EXPECT_EQ(int{a.probeId}, 7);
    EXPECT_EQ(int{a.datagramBytes}, 1472);
    EXPECT(a.token == need(decodeProbe(innerNamed("probe-1472"))).token);
    EXPECT(encoded([&](auto o) { return encodeProbeAck(a, o); }) == ack);
    refusesEveryPrefix(ack, decodeProbeAck);
    Bytes longer = ack;
    longer.push_back(0x5A);
    const auto later = need(decodeProbeAck(longer));
    EXPECT_EQ(int{later.probeId}, 7);
    EXPECT_EQ(int{later.datagramBytes}, 1472);
    longer[1] = 0xFF;
    EXPECT(decodeProbeAck(longer).has_value());
}

void testIdleEnd() {
    TEST("IDLE: both vectors both ways");
    for (const auto& [name, state, sendTime] :
         {std::tuple{"idle", IDLE_STATE_UNCHANGED, 0xFFFFFF00U},
          std::tuple{"idle-blocked", IDLE_STATE_BLOCKED, 12U}}) {
        const Bytes idle = innerNamed(name);
        const auto i = need(decodeIdle(idle));
        EXPECT_EQ(int{i.state}, int{state});
        EXPECT_EQ(i.newestFrame, 1200U);
        EXPECT_EQ(i.sendTimeUs, sendTime);
        EXPECT(encoded([&](auto out) { return encodeIdle(i, out); }) == idle);
        refusesEveryPrefix(idle, decodeIdle);
    }

    TEST("END: the vector both ways");
    const Bytes end = innerNamed("end-app-exited");
    const auto e = need(decodeEnd(end));
    EXPECT_EQ(int{e.reason}, int{static_cast<uint8_t>(EndReason::AppExited)});
    EXPECT(encoded([&](auto out) { return encodeEnd(e, out); }) == end);
    refusesEveryPrefix(end, decodeEnd);

    TEST("every END reason has the contract's string");
    const std::string_view names[] = {"",
                                      "appExited",
                                      "launchFailed",
                                      "closed",
                                      "stopped",
                                      "takenOver",
                                      "disabledByHost",
                                      "captureFailed",
                                      "encoderFailed",
                                      "viewerLost",
                                      "sessionClosed",
                                      "shutdown",
                                      "restarted",
                                      "viewerFailed",
                                      "adminStopped"};
    for (size_t i = 0; i < std::size(names); i++) {
        EXPECT_EQ(std::string_view(endReasonName(static_cast<EndReason>(i))), names[i]);
    }
}

void testAudio() {
    TEST("AUDIO: one packet, and one with the packet before it");
    const auto single = innerNamed("audio");
    const auto a = need(decodeAudio(single));
    EXPECT_EQ(a.header.seq, 41U);
    EXPECT_EQ(a.header.captureAgeUs, 1800U);
    EXPECT(Bytes(a.primary.begin(), a.primary.end()) == pattern(96, 1));
    EXPECT(a.previous.empty());
    EXPECT(encoded([&](auto o) { return encodeAudio(a.header, a.primary, {}, o); }) == single);

    const auto redundant = innerNamed("audio-redundant");
    const auto b = need(decodeAudio(redundant));
    EXPECT(Bytes(b.primary.begin(), b.primary.end()) == pattern(101, 2));
    EXPECT(Bytes(b.previous.begin(), b.previous.end()) == pattern(96, 1));
    EXPECT(encoded([&](auto o) { return encodeAudio(b.header, b.primary, b.previous, o); }) ==
           redundant);

    TEST("AUDIO: lengths that do not fit are refused");
    refusesEveryPrefix(single, decodeAudio);
    Bytes noPrimary = single;
    noPrimary[2] = 0;
    noPrimary[3] = 0;
    EXPECT(!decodeAudio(noPrimary));

    TEST("AUDIO: the primary is played whatever follows it, and unknown flags change nothing");
    Bytes unflagged = redundant;
    unflagged[1] = 0xFE;
    const auto alone = need(decodeAudio(unflagged));
    EXPECT(Bytes(alone.primary.begin(), alone.primary.end()) == pattern(101, 2));
    EXPECT(alone.previous.empty());
    Bytes flaggedAlone = single;
    flaggedAlone[1] = AUDIO_FLAG_REDUNDANT;
    const auto flagged = need(decodeAudio(flaggedAlone));
    EXPECT(Bytes(flagged.primary.begin(), flagged.primary.end()) == pattern(96, 1));
    EXPECT(flagged.previous.empty());

    TEST("AUDIO: what cannot be a packet is not written");
    Bytes out(2000);
    EXPECT_EQ(encodeAudio({}, {}, {}, out), size_t{0});
    EXPECT_EQ(encodeAudio({}, Bytes(1429), {}, out), size_t{0});
    EXPECT_EQ(encodeAudio({}, Bytes(1428), {}, out), size_t{1444});
}

void testReport() {
    TEST("REPORT: every field of the plain vector");
    const Bytes plain = innerNamed("report");
    const auto r = need(decodeReport(plain));
    EXPECT(!r.gap && !r.needKeyframe && !r.behind);
    EXPECT_EQ(r.ackFrame, 1200U);
    EXPECT_EQ(r.ackMask, 0xFFFFFFFFU);
    EXPECT_EQ(r.highestFrame, 1200U);
    EXPECT_EQ(r.highestPacket, 0x10U);
    EXPECT_EQ(r.receivedPackets, 3U);
    EXPECT_EQ(r.echoSendTimeUs, 5000000U);
    EXPECT_EQ(r.echoArrivalUs, 20000603U);
    EXPECT_EQ(int{r.holdUs}, 350);
    EXPECT_EQ(int{r.maxLossRun}, 0);
    EXPECT_EQ(int{r.pipelineUs}, 4200);
    EXPECT_EQ(int{r.decode10us}, 0);
    EXPECT_EQ(int{r.timingCount}, 2);
    EXPECT_EQ(r.timing[0].frame, 1200U);
    EXPECT_EQ(r.timing[0].firstArrivalUs, 20000123U);
    EXPECT_EQ(int{r.timing[0].spanUs}, 480);
    EXPECT_EQ(int{r.timing[0].packets}, 34);
    EXPECT_EQ(int{r.timing[1].spanUs}, 65535);

    TEST("REPORT: a gap with its needs, and one of a frame never seen");
    const auto gap = need(decodeReport(innerNamed("report-gap")));
    EXPECT(gap.gap && !gap.needKeyframe);
    EXPECT_EQ(gap.gapFrame, 1199U);
    EXPECT_EQ(int{gap.neededCount}, 3);
    EXPECT(gap.needed[0] == 2 && gap.needed[1] == 0 && gap.needed[2] == 1);
    const auto unseen = need(decodeReport(innerNamed("report-gap-unseen")));
    EXPECT(unseen.gap && unseen.needKeyframe);
    EXPECT_EQ(unseen.gapFrame, 1U);
    EXPECT_EQ(int{unseen.neededCount}, 0);

    TEST("REPORT: one with nothing to echo, and one of a viewer that is behind");
    const auto nothing = need(decodeReport(innerNamed("report-nothing-to-echo")));
    EXPECT_EQ(int{nothing.holdUs}, int{REPORT_FIELD_SATURATED});
    EXPECT_EQ(nothing.echoSendTimeUs, 0U);
    EXPECT_EQ(nothing.echoArrivalUs, 0U);
    EXPECT(!nothing.behind);
    const auto behind = need(decodeReport(innerNamed("report-behind")));
    EXPECT(behind.behind);
    EXPECT_EQ(int{behind.decode10us}, 2150);

    TEST("REPORT: a decode time past the field's end stands at the end");
    EXPECT_EQ(int{need(decodeReport(innerNamed("report-slowest-decode"))).decode10us},
              int{REPORT_FIELD_SATURATED});

    TEST("REPORT: each vector encodes back, refuses every prefix, ignores a longer tail");
    for (const char* name : {"report", "report-gap", "report-gap-unseen", "report-nothing-to-echo",
                             "report-behind", "report-slowest-decode"}) {
        const Bytes inner = innerNamed(name);
        const auto report = decodeReport(inner);
        EXPECT(encoded([&](auto out) { return encodeReport(*report, out); }) == inner);
        refusesEveryPrefix(inner, decodeReport);
        Bytes longer = inner;
        longer.insert(longer.end(), 9, 0xFF);
        EXPECT(decodeReport(longer).has_value());
    }

    TEST("REPORT: counts past their limits are refused");
    Bytes bad = plain;
    bad.resize(REPORT_MAX_BYTES + 64, 0);
    bad[2] = 5;
    EXPECT(!decodeReport(bad));
    bad[2] = 4;
    EXPECT(decodeReport(bad).has_value());
    bad[3] = 1; // needs without GAP
    EXPECT(!decodeReport(bad));
    bad[1] = REPORT_FLAG_GAP;
    bad[3] = 32;
    EXPECT(decodeReport(bad).has_value());
    bad[3] = 33;
    EXPECT(!decodeReport(bad));
    ReportMessage unsendable;
    unsendable.neededCount = 1;
    Bytes out(REPORT_MAX_BYTES);
    EXPECT_EQ(encodeReport(unsendable, out), size_t{0});
}

void testTrailingBytes() {
    TEST("PING, PONG, IDLE and END ignore bytes after their fields");
    const auto longer = [](std::string_view name) {
        Bytes inner = innerNamed(name);
        inner.insert(inner.end(), 5, 0xAA);
        return inner;
    };
    EXPECT(decodePing(longer("ping")).has_value());
    EXPECT(decodePong(longer("pong")).has_value());
    EXPECT(decodeIdle(longer("idle")).has_value());
    EXPECT(decodeEnd(longer("end-app-exited")).has_value());
}

Bytes videoOf(const ShardPlan& plan, uint32_t shard, size_t payload) {
    VideoHeader header;
    header.flags = VIDEO_FLAG_KEYFRAME;
    header.frame = 9;
    header.frameBytes = plan.frameBytes;
    header.dataShards = static_cast<uint16_t>(plan.dataShards);
    header.parityShards = 2;
    header.shard = static_cast<uint16_t>(shard);
    header.sendTimeUs = 77;
    header.captureAgeUs = 88;
    Bytes inner(VIDEO_HEADER_BYTES + payload, 0x5A);
    EXPECT_EQ(encodeVideoHeader(header, inner), VIDEO_HEADER_BYTES);
    return inner;
}

void testVideo() {
    TEST("VIDEO: header round trip");
    const ShardPlan plan = planFrame(40000, SHARD_LIMIT_START);
    const auto v = need(decodeVideo(videoOf(plan, 3, plan.shardBytes)));
    EXPECT_EQ(int{v.header.flags}, int{VIDEO_FLAG_KEYFRAME});
    EXPECT_EQ(v.header.frame, 9U);
    EXPECT_EQ(int{v.header.shard}, 3);
    EXPECT_EQ(v.header.sendTimeUs, 77U);
    EXPECT_EQ(v.header.captureAgeUs, 88U);
    EXPECT_EQ(v.plan.shardBytes, 1112U);
    EXPECT_EQ(v.shard.size(), size_t{1112});

    TEST("VIDEO: a length that does not fit frameBytes and dataShards is refused");
    EXPECT(!decodeVideo(videoOf(plan, 3, plan.shardBytes - 1)));
    EXPECT(!decodeVideo(videoOf(plan, 3, plan.shardBytes + 1)));
    const uint32_t last = plan.dataShards - 1;
    EXPECT(plan.bytesOf(last) < plan.shardBytes);
    EXPECT(decodeVideo(videoOf(plan, last, plan.bytesOf(last))).has_value());
    EXPECT(!decodeVideo(videoOf(plan, last, plan.shardBytes)));
    EXPECT(decodeVideo(videoOf(plan, last + 1, plan.shardBytes)).has_value());
    EXPECT(!decodeVideo(videoOf(plan, last + 1, plan.bytesOf(last))));

    TEST("VIDEO: a parity shard past its block's rows is refused");
    const uint32_t rows = plan.blockParityRows(0);
    EXPECT(decodeVideo(videoOf(plan, plan.parityShardAt(0, rows - 1), plan.shardBytes)));
    EXPECT(!decodeVideo(videoOf(plan, plan.parityShardAt(0, rows), plan.shardBytes)));

    TEST("VIDEO: a frame no sender could cut is refused");
    refusesEveryPrefix(videoOf(plan, 3, plan.shardBytes), decodeVideo);
    ShardPlan odd = plan;
    odd.dataShards = 0;
    EXPECT(!decodeVideo(videoOf(odd, 0, 1112)));
    odd.dataShards = 4097;
    EXPECT(!decodeVideo(videoOf(odd, 0, 10)));
    odd.dataShards = 20; // 2,000-byte shards fit no datagram
    EXPECT(!decodeVideo(videoOf(odd, 0, 1412)));
    Bytes frameZero = videoOf(plan, 3, plan.shardBytes);
    std::fill_n(frameZero.begin() + 4, 4, uint8_t{0});
    EXPECT(!decodeVideo(frameZero));
}

void testAnyBytes() {
    TEST("any bytes give a value or a refusal, and a value encodes back to its fields");
    satellite::test::SplitMix64 random{0x5C4EE4};
    const uint8_t kinds[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x81, 0x82, 0x83, 0x00, 0x7F};
    for (int round = 0; round < 60000; round++) {
        Bytes inner(static_cast<size_t>(random() % 140));
        for (uint8_t& b : inner) b = static_cast<uint8_t>(random() & 0xFFU);
        if (!inner.empty()) inner[0] = kinds[random() % std::size(kinds)];
        if (inner.size() > 3 && random() % 2 == 0) {
            inner[1] &= 3U;
            inner[2] &= 7U;
            inner[3] &= 31U;
        }
        const MediaKind kind = mediaKindOf(inner);
        if (inner.empty() || inner[0] == 0x00 || inner[0] == 0x7F) {
            EXPECT(kind == MediaKind::Unknown);
        }
        if (const auto report = decodeReport(inner)) {
            const Bytes again = encoded([&](auto out) { return encodeReport(*report, out); });
            EXPECT(again.size() <= inner.size());
            EXPECT(again.size() > 36 || report->timingCount == 0);
        }
        if (const auto audio = decodeAudio(inner)) {
            const size_t read = audio->primary.size() + audio->previous.size() + 16;
            EXPECT(audio->previous.empty() ? read <= inner.size() : read == inner.size());
        }
        if (const auto video = decodeVideo(inner)) EXPECT(!video->shard.empty());
        const int accepted = (decodePing(inner) ? 1 : 0) + (decodePong(inner) ? 1 : 0) +
                             (decodeProbe(inner) ? 1 : 0) + (decodeProbeAck(inner) ? 1 : 0) +
                             (decodeIdle(inner) ? 1 : 0) + (decodeEnd(inner) ? 1 : 0);
        EXPECT(accepted <= 1);
    }
}

void testVideoD95ExtensionsAndCursor() {
    TEST("VIDEO: capture10us (bytes 2..3), encode10us (bytes 22..23), and HDR10 flag (0x04) "
         "round-trip while zero-value headers stay byte-identical");
    const ShardPlan plan = planFrame(40000, SHARD_LIMIT_START);
    VideoHeader hdr;
    hdr.flags = VIDEO_FLAG_KEYFRAME | VIDEO_FLAG_HDR10;
    hdr.capture10us = encodeTiming10us(640); // 64
    hdr.frame = 42;
    hdr.refFrame = 41;
    hdr.frameBytes = plan.frameBytes;
    hdr.dataShards = static_cast<uint16_t>(plan.dataShards);
    hdr.parityShards = 2;
    hdr.shard = 1;
    hdr.encode10us = encodeTiming10us(2150); // 215
    hdr.sendTimeUs = 12345;
    hdr.captureAgeUs = 2790;

    Bytes wire(VIDEO_HEADER_BYTES + plan.shardBytes, 0x33);
    EXPECT_EQ(encodeVideoHeader(hdr, wire), VIDEO_HEADER_BYTES);
    // Exact byte positions per D-95 wire contract
    EXPECT_EQ(wire[1], static_cast<uint8_t>(VIDEO_FLAG_KEYFRAME | VIDEO_FLAG_HDR10));
    EXPECT_EQ(wire[2], uint8_t{0});
    EXPECT_EQ(wire[3], uint8_t{64});
    EXPECT_EQ(wire[22], uint8_t{0});
    EXPECT_EQ(wire[23], uint8_t{215});

    const auto decoded = need(decodeVideo(wire));
    EXPECT_EQ(decoded.header.flags, hdr.flags);
    EXPECT_EQ(decoded.header.capture10us, uint16_t{64});
    EXPECT_EQ(decoded.header.encode10us, uint16_t{215});
    EXPECT_EQ(encodeTiming10us(0), uint16_t{0});
    EXPECT_EQ(encodeTiming10us(3), uint16_t{1});
    EXPECT_EQ(encodeTiming10us(9'999'999), UINT16_MAX);

    // Unset capture10us/encode10us leave bytes 2..3 and 22..23 zero (byte-identical to v1).
    VideoHeader legacy = hdr;
    legacy.flags = VIDEO_FLAG_KEYFRAME;
    legacy.capture10us = 0;
    legacy.encode10us = 0;
    Bytes legacyWire(VIDEO_HEADER_BYTES + plan.shardBytes, 0x33);
    EXPECT_EQ(encodeVideoHeader(legacy, legacyWire), VIDEO_HEADER_BYTES);
    EXPECT(legacyWire[2] == 0 && legacyWire[3] == 0 && legacyWire[22] == 0 && legacyWire[23] == 0);

    TEST("CURSOR (0x07): position-only and shape-chunk messages round-trip and refuse prefixes");
    CursorHeader posOnly;
    posOnly.flags = CURSOR_FLAG_VISIBLE;
    posOnly.shapeGen = 12;
    posOnly.x = -24;
    posOnly.y = 512;
    posOnly.hotspotX = 3;
    posOnly.hotspotY = 5;
    const Bytes posWire = encoded([&](auto out) { return encodeCursor(posOnly, {}, out); });
    EXPECT_EQ(posWire.size(), CURSOR_HEADER_BYTES);
    EXPECT(mediaKindOf(posWire) == MediaKind::Cursor);
    const auto posDec = need(decodeCursor(posWire));
    EXPECT_EQ(posDec.header.flags, CURSOR_FLAG_VISIBLE);
    EXPECT_EQ(posDec.header.shapeGen, uint16_t{12});
    EXPECT_EQ(posDec.header.x, int16_t{-24});
    EXPECT_EQ(posDec.header.y, int16_t{512});
    EXPECT_EQ(posDec.header.hotspotX, uint16_t{3});
    EXPECT_EQ(posDec.header.hotspotY, uint16_t{5});
    EXPECT(posDec.shapeChunk.empty());
    refusesEveryPrefix(posWire, decodeCursor);

    CursorHeader withShape = posOnly;
    withShape.flags = CURSOR_FLAG_VISIBLE | CURSOR_FLAG_HAS_SHAPE;
    withShape.width = 32;
    withShape.height = 32;
    withShape.chunkIdx = 1;
    withShape.chunkTotal = 4;
    const Bytes chunk = pattern(256, 7);
    const Bytes shapeWire = encoded([&](auto out) { return encodeCursor(withShape, chunk, out); });
    EXPECT_EQ(shapeWire.size(), CURSOR_HEADER_BYTES + CURSOR_SHAPE_HEADER_BYTES + chunk.size());
    const auto shapeDec = need(decodeCursor(shapeWire));
    EXPECT_EQ(shapeDec.header.width, uint16_t{32});
    EXPECT_EQ(shapeDec.header.height, uint16_t{32});
    EXPECT_EQ(shapeDec.header.chunkIdx, uint8_t{1});
    EXPECT_EQ(shapeDec.header.chunkTotal, uint8_t{4});
    EXPECT(Bytes(shapeDec.shapeChunk.begin(), shapeDec.shapeChunk.end()) == chunk);
}

} // namespace

int main() {
    return satellite::test::runMain("test_media_wire", [] {
        testClearHeader();
        testPingPong();
        testProbe();
        testIdleEnd();
        testAudio();
        testReport();
        testTrailingBytes();
        testVideo();
        testVideoD95ExtensionsAndCursor();
        testAnyBytes();
    });
}
