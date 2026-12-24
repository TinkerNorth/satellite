// SPDX-License-Identifier: LGPL-3.0-or-later
// The media lane's keys, sealing and replay window. The vectors are the ones
// every client pins, so a drift here is a wire break.
#include "screen_test_support.h"

#include "adapters/screen/gf_kernel.h"
#include "core/hex.h"
#include "core/screen/media_wire.h"
#include "fixtures/screen-vectors/screen_vectors.h"
#include "net/media_crypto.h"
#include "test_util.h"

#include <algorithm>
#include <string>
#include <string_view>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

MediaKeyBytes keyOf(MediaDirection direction, uint32_t streamId = screen_vectors::kStreamId) {
    const Bytes pairing = fromHex(screen_vectors::kPairingKey);
    const Bytes salt = fromHex(screen_vectors::kStreamSalt);
    return deriveMediaKey(std::span(pairing).first<CRYPTO_KEY_SIZE>(),
                          std::span(salt).first<STREAM_SALT_BYTES>(), direction, streamId);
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
    Bytes datagram(MEDIA_CLEAR_HEADER_BYTES, 0);
    datagram.insert(datagram.end(), inner.begin(), inner.end());
    datagram.resize(datagram.size() + MEDIA_TAG_BYTES, 0);
    return datagram;
}

void testKeys() {
    TEST("mediaKey: both directions of the vector, and each input moves it");
    const MediaKeyBytes up = keyOf(MediaDirection::ClientToHost);
    const MediaKeyBytes down = keyOf(MediaDirection::HostToClient);
    EXPECT_EQ(hexEncode(up.data(), up.size()), std::string(screen_vectors::kUpKey));
    EXPECT_EQ(hexEncode(down.data(), down.size()), std::string(screen_vectors::kDownKey));
    EXPECT(keyOf(MediaDirection::ClientToHost, screen_vectors::kStreamId + 1) != up);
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
            Bytes inner(VIDEO_HEADER_BYTES);
            EXPECT_EQ(encodeVideoHeader(header, inner), VIDEO_HEADER_BYTES);
            inner.insert(inner.end(), shards[n].begin(), shards[n].end());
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
        if (!aes256GcmAvailable()) {
            std::printf("  AES-256-GCM: not on this CPU, so its vectors are skipped\n");
        }
        testKeys();
        testDatagramVectors();
        testFlightVectors();
        testOpenRefusals();
        testReplayWindow();
        return 0;
    });
}
