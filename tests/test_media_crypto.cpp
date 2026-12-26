// SPDX-License-Identifier: LGPL-3.0-or-later
// The media lane's keys, sealing and replay window. The vectors are the ones
// every client pins, so a drift here is a wire break.
#include "screen_test_support.h"

#include "adapters/screen/gf_kernel.h"
#include "core/hex.h"
#include "core/screen/media_wire.h"
#include "core/screen/send_controller.h"
#include "fixtures/screen-vectors/screen_vectors.h"
#include "net/media_crypto.h"
#include "test_env.h"
#include "test_util.h"

#include <algorithm>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

MediaKeyBytes keyOf(MediaDirection direction, uint32_t streamId = screen_vectors::kStreamId) {
    const Bytes pairing = fromHex(screen_vectors::kPairingKey);
    const Bytes salt = fromHex(screen_vectors::kStreamSalt);
    const Bytes viewer = fromHex(screen_vectors::kViewerSalt);
    return deriveMediaKey(std::span(pairing).first<CRYPTO_KEY_SIZE>(),
                          std::span(salt).first<STREAM_SALT_BYTES>(),
                          std::span(viewer).first<VIEWER_SALT_BYTES>(), direction, streamId);
}

std::string sha256(const Bytes& bytes) {
    std::array<uint8_t, crypto_hash_sha256_BYTES> hash{};
    crypto_hash_sha256(hash.data(), bytes.data(), bytes.size());
    return hexEncode(hash.data(), hash.size());
}

MediaCipher cipherNamed(std::string_view name) {
    return name == mediaCipherName(MediaCipher::Aes256Gcm) ? MediaCipher::Aes256Gcm
                                                           : MediaCipher::ChaCha20Poly1305;
}

bool cannotRun(MediaCipher cipher) {
    return cipher == MediaCipher::Aes256Gcm && !aes256GcmAvailable();
}

// Room for the header and the tag around the message.
Bytes framed(const Bytes& inner) {
    Bytes datagram(MEDIA_CLEAR_HEADER_BYTES + inner.size() + MEDIA_TAG_BYTES, 0);
    std::copy(inner.begin(), inner.end(), datagram.begin() + MEDIA_CLEAR_HEADER_BYTES);
    return datagram;
}

void testKeys() {
    TEST("mediaKey: both directions of the vector, and each input moves it");
    const MediaKeyBytes up = keyOf(MediaDirection::ClientToHost);
    const MediaKeyBytes down = keyOf(MediaDirection::HostToClient);
    EXPECT_EQ(hexEncode(up.data(), up.size()), std::string(screen_vectors::kUpKey));
    EXPECT_EQ(hexEncode(down.data(), down.size()), std::string(screen_vectors::kDownKey));
    EXPECT(keyOf(MediaDirection::ClientToHost, screen_vectors::kStreamId + 1) != up);
    const MediaKeyBytes pairing{1};
    const StreamSalt stream{2};
    const auto up3 = [&](const ViewerSalt& viewer) {
        return deriveMediaKey(pairing, stream, viewer, MediaDirection::ClientToHost, 3);
    };
    EXPECT(up3({4}) != up3({5}));

    TEST("viewerTag: the vector, and another viewer's is another");
    const Bytes salt = fromHex(screen_vectors::kViewerSalt);
    const ViewerTag tag = viewerTag(std::span(salt).first<VIEWER_SALT_BYTES>());
    EXPECT_EQ(hexEncode(tag.data(), tag.size()), std::string(screen_vectors::kViewerTag));
    EXPECT(viewerTag(ViewerSalt{4}) != viewerTag(ViewerSalt{5}));

    TEST("probe tokens: never the same twice, and another stream's are others");
    ProbeTokens tokens;
    ProbeTokens others;
    std::set<ProbeToken> seen;
    for (int i = 0; i < 1000; i++) {
        seen.insert(tokens.next());
        seen.insert(others.next());
    }
    EXPECT_EQ(seen.size(), size_t{2000});
}

void testDatagramVectors() {
    TEST("every datagram vector: sealed byte for byte, and opened");
    for (const screen_vectors::Datagram& v : screen_vectors::kDatagrams) {
        const MediaCipher cipher = cipherNamed(v.aead);
        if (cannotRun(cipher)) continue;
        const MediaKeyBytes keyBytes =
            keyOf(v.up ? MediaDirection::ClientToHost : MediaDirection::HostToClient);
        const Bytes inner = fromHex(v.inner);
        const Bytes sealed = fromHex(v.datagram);

        const MediaKey key(cipher, keyBytes);
        Bytes datagram = framed(inner);
        EXPECT(encodeClearHeader({screen_vectors::kStreamId, v.packetNumber}, datagram));
        EXPECT(key.seal(v.packetNumber, datagram));
        EXPECT(datagram == sealed);

        MediaOpener opener(cipher, keyBytes, screen_vectors::kStreamId);
        Bytes received = sealed;
        const auto opened = need(opener.open(received));
        EXPECT_EQ(opened.packetNumber, v.packetNumber);
        EXPECT(Bytes(opened.inner.begin(), opened.inner.end()) == inner);
    }
}

void testFlightVectors() {
    TEST("every flight vector: shards, parity, headers and seals of a whole frame");
    for (const screen_vectors::Flight& v : screen_vectors::kFlights) {
        const Bytes frame = pattern(v.frameBytes, v.seed);
        const ShardPlan plan = planFrame(v.frameBytes, v.shardLimit);
        EXPECT_EQ(plan.dataShards, v.dataShards);
        EXPECT_EQ(plan.shardBytes, v.shardSize);
        EXPECT_EQ(plan.blocks, v.blocks);

        std::vector<Bytes> shards;
        for (uint32_t i = 0; i < plan.dataShards; i++) {
            const auto from = frame.begin() + plan.offsetOf(i);
            shards.emplace_back(from, from + plan.bytesOf(i));
        }
        for (uint32_t p = 0; p < v.parityShards; p++) {
            const uint32_t shard = plan.dataShards + p;
            Bytes bytes(plan.shardBytes);
            const std::array<std::span<uint8_t>, 1> row{std::span(bytes)};
            EXPECT(writeParityRows(plan, plan.blockOf(shard), plan.rowOf(shard), frame, row,
                                   fastestGfKernel().multiplyAdd));
            shards.push_back(bytes);
        }
        Bytes joined;
        for (const Bytes& shard : shards) joined.insert(joined.end(), shard.begin(), shard.end());
        EXPECT_EQ(sha256(joined), std::string(v.shardsSha256));

        const MediaCipher cipher = cipherNamed(v.aead);
        if (cannotRun(cipher)) continue;
        const MediaKeyBytes keyBytes = keyOf(MediaDirection::HostToClient);
        const MediaKey key(cipher, keyBytes);
        MediaOpener opener(cipher, keyBytes, screen_vectors::kStreamId);
        Bytes all;
        for (uint32_t n = 0; n < shards.size(); n++) {
            VideoHeader header;
            header.flags = v.flags;
            header.frame = v.frame;
            header.refFrame = v.refFrame;
            header.frameBytes = v.frameBytes;
            header.dataShards = static_cast<uint16_t>(v.dataShards);
            header.parityShards = static_cast<uint16_t>(v.parityShards);
            header.shard = static_cast<uint16_t>(n);
            header.sendTimeUs = v.sendTimeUsBase + n * v.sendTimeUsStep;
            header.captureAgeUs = v.captureAgeUs;
            Bytes inner(VIDEO_HEADER_BYTES + shards[n].size());
            EXPECT_EQ(encodeVideoHeader(header, std::span(inner).first(VIDEO_HEADER_BYTES)),
                      VIDEO_HEADER_BYTES);
            std::copy(shards[n].begin(), shards[n].end(), inner.begin() + VIDEO_HEADER_BYTES);
            Bytes datagram = framed(inner);
            const uint64_t number = v.firstPacketNumber + n;
            EXPECT(encodeClearHeader({screen_vectors::kStreamId, number}, datagram));
            EXPECT(key.seal(number, datagram));
            if (n == 0) EXPECT(datagram == fromHex(v.firstDatagram));
            if (n + 1 == shards.size()) EXPECT(datagram == fromHex(v.lastDatagram));
            all.insert(all.end(), datagram.begin(), datagram.end());

            const auto opened = need(opener.open(datagram));
            const auto video = need(decodeVideo(opened.inner));
            EXPECT(std::equal(video.shard.begin(), video.shard.end(), shards[n].begin(),
                              shards[n].end()));
        }
        EXPECT_EQ(sha256(all), std::string(v.datagramsSha256));
    }
}

Bytes shardOf(const ShardPlan& plan, const Bytes& frame, uint32_t shard) {
    Bytes bytes(plan.shardBytes);
    const std::array<std::span<uint8_t>, 1> row{std::span(bytes)};
    EXPECT(writeParityRows(plan, plan.blockOf(shard), plan.rowOf(shard), frame, row,
                           fastestGfKernel().multiplyAdd));
    return bytes;
}

const screen_vectors::Flight& flightNamed(std::string_view name) {
    for (const screen_vectors::Flight& flight : screen_vectors::kFlights) {
        if (name == flight.name) return flight;
    }
    EXPECT(false);
    return screen_vectors::kFlights[0];
}

void testRepairVectors() {
    TEST("every repair vector: the report asks, and the controller answers with those shards");
    for (const screen_vectors::Repair& v : screen_vectors::kRepairs) {
        const screen_vectors::Flight& f = flightNamed(v.flight);
        const ShardPlan plan = planFrame(f.frameBytes, f.shardLimit);
        const MediaCipher cipher = cipherNamed(v.aead);
        if (cannotRun(cipher)) continue;

        MediaOpener up(cipher, keyOf(MediaDirection::ClientToHost), screen_vectors::kStreamId);
        Bytes asked = fromHex(v.reportDatagram);
        const auto opened = need(up.open(asked));
        EXPECT_EQ(opened.packetNumber, v.reportPacketNumber);
        EXPECT(Bytes(opened.inner.begin(), opened.inner.end()) == fromHex(v.report));
        const ReportMessage report = need(decodeReport(opened.inner));

        SendLimits limits;
        limits.bitrate = {33'333, 20'000'000, 1'000'000, 60'000'000};
        SendController controller(limits, f.frame - 1);
        SentFlight sent;
        sent.frame = f.frame;
        sent.refFrame = f.refFrame;
        sent.plan = plan;
        sent.parityShards = f.parityShards;
        sent.firstSendUs = f.sendTimeUsBase;
        controller.onFlightStarted(sent);
        // The report tells a round trip of a millisecond, which leaves time to repair.
        const uint64_t nowUs = uint64_t{report.echoSendTimeUs} + report.holdUs + 1'000;
        const auto order = need(controller.onReport(report, v.reportPacketNumber, nowUs));

        const Bytes frame = pattern(f.frameBytes, f.seed);
        const MediaKey key(cipher, keyOf(MediaDirection::HostToClient));
        size_t n = 0;
        for (uint32_t block = 0; block < plan.blocks; block++) {
            for (uint32_t i = 0; i < order.blocks[block].count; i++, n++) {
                EXPECT(n < v.shards.size());
                if (n >= v.shards.size()) return;
                const uint32_t row = order.blocks[block].firstRow + i;
                const uint32_t shard = plan.parityShardAt(block, row);
                EXPECT_EQ(shard, v.shards[n].shard);
                EXPECT_EQ(block, v.shards[n].block);
                EXPECT_EQ(row, v.shards[n].row);
                VideoHeader header;
                header.flags = v.flags;
                header.frame = f.frame;
                header.refFrame = f.refFrame;
                header.frameBytes = f.frameBytes;
                header.dataShards = static_cast<uint16_t>(f.dataShards);
                header.parityShards = static_cast<uint16_t>(f.parityShards);
                header.shard = static_cast<uint16_t>(shard);
                header.sendTimeUs = v.sendTimeUsBase + static_cast<uint32_t>(n) * v.sendTimeUsStep;
                header.captureAgeUs = v.captureAgeUs;
                const Bytes parity = shardOf(plan, frame, shard);
                Bytes inner(VIDEO_HEADER_BYTES + parity.size());
                EXPECT_EQ(encodeVideoHeader(header, std::span(inner).first(VIDEO_HEADER_BYTES)),
                          VIDEO_HEADER_BYTES);
                std::copy(parity.begin(), parity.end(), inner.begin() + VIDEO_HEADER_BYTES);
                Bytes datagram = framed(inner);
                const uint64_t number = v.firstPacketNumber + n;
                EXPECT(encodeClearHeader({screen_vectors::kStreamId, number}, datagram));
                EXPECT(key.seal(number, datagram));
                EXPECT(datagram == fromHex(v.shards[n].datagram));
            }
        }
        EXPECT_EQ(n, v.shards.size());
    }
}

void testOpenRefusals() {
    for (const MediaCipher cipher : {MediaCipher::ChaCha20Poly1305, MediaCipher::Aes256Gcm}) {
        if (cannotRun(cipher)) continue;
        const MediaKeyBytes keyBytes = keyOf(MediaDirection::ClientToHost);
        MediaSealer sealer(cipher, keyBytes, 7);
        MediaOpener opener(cipher, keyBytes, 7);
        Bytes inner(PING_BYTES);
        encodePing({3, 4}, inner);

        TEST("open: any flipped bit is refused and moves no window");
        Bytes sealed = framed(inner);
        EXPECT(sealer.seal(sealed) == uint64_t{0});
        for (size_t i = 0; i < sealed.size(); i++) {
            Bytes forged = sealed;
            forged[i] ^= 0x10U;
            EXPECT(!opener.open(forged));
        }
        EXPECT(!opener.window().any());

        TEST("open: a datagram is accepted once");
        Bytes first = sealed;
        Bytes second = sealed;
        EXPECT(opener.open(first).has_value());
        EXPECT(!opener.open(second));

        TEST("open: another stream's and the other direction's are refused");
        MediaOpener otherStream(cipher, keyBytes, 8);
        Bytes a = sealed;
        EXPECT(!otherStream.open(a));
        MediaOpener otherWay(cipher, keyOf(MediaDirection::HostToClient), 7);
        Bytes b = sealed;
        EXPECT(!otherWay.open(b));

        TEST("seal: every datagram takes the next number; one that does not fit takes none");
        Bytes next = framed(inner);
        EXPECT(sealer.seal(next) == uint64_t{1});
        Bytes empty(MEDIA_OVERHEAD_BYTES);
        EXPECT(!sealer.seal(empty));
        Bytes huge(MEDIA_DATAGRAM_MAX_BYTES + 1);
        EXPECT(!sealer.seal(huge));
        Bytes tiny(4);
        EXPECT(!sealer.seal(tiny));
        EXPECT_EQ(sealer.nextPacketNumber(), uint64_t{2});
    }
}

void testReplayWindow() {
    TEST("replay window: exactly the 16,384 below the highest");
    ReplayWindow window;
    EXPECT(window.fresh(0));
    window.accept(100000);
    EXPECT(!window.fresh(100000));
    EXPECT(window.fresh(100001));
    EXPECT(window.fresh(100000 - 16384));
    EXPECT(!window.fresh(100000 - 16385));
    window.accept(100000 - 16384);
    EXPECT(!window.fresh(100000 - 16384));
    window.accept(100000 - 16385); // below it: no mark, no move
    EXPECT_EQ(window.highest(), uint64_t{100000});

    TEST("replay window: a jump past the whole window forgets it, and only it");
    window.accept(100000 + 5'000'000'000ULL);
    EXPECT(!window.fresh(100000));
    EXPECT(window.fresh(100000 + 5'000'000'000ULL - 16384));

    TEST("replay window: agrees with a set for a million reordered numbers");
    satellite::test::SplitMix64 random{0x4E91A7};
    ReplayWindow real;
    std::vector<bool> seen(3'000'000, false);
    uint64_t highest = 0;
    bool any = false;
    bool agrees = true;
    for (int i = 0; i < 1'000'000; i++) {
        const uint64_t reach = random() % 100 == 0 ? 20000 : 40;
        const uint64_t base = highest + 3 > reach ? highest + 3 - reach : 0;
        const uint64_t n = std::min<uint64_t>(base + random() % (reach + 1), seen.size() - 1);
        const bool expected = !any || n > highest || (highest - n <= 16384 && !seen[n]);
        agrees = agrees && real.fresh(n) == expected;
        if (!expected) continue;
        real.accept(n);
        seen[n] = true;
        highest = any ? std::max(highest, n) : n;
        any = true;
    }
    EXPECT(agrees);
    EXPECT(highest > 100000);
}

} // namespace

int main() {
    return satellite::test::runMain("test_media_crypto", [] {
        if (sodium_init() < 0) return 1;
        // A lane whose runner has AES says so, and then a skip is a failure.
        const bool mustRunAes =
            satellite::test::environmentValue("SATELLITE_TEST_CPU_HAS_AES").has_value();
        TEST("AES-256-GCM runs wherever the runner is said to have it");
        EXPECT(aes256GcmAvailable() || !mustRunAes);
        if (!aes256GcmAvailable()) {
            std::printf("  AES-256-GCM: not on this CPU, so its vectors are skipped\n");
        }
        testKeys();
        testDatagramVectors();
        testFlightVectors();
        testRepairVectors();
        testOpenRefusals();
        testReplayWindow();
        return 0;
    });
}
