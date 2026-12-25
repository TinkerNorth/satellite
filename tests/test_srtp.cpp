// SPDX-License-Identifier: LGPL-3.0-or-later
// SRTP & SRTCP cryptographic test vectors:
//   * RFC 7714 §16.1 / §16.2 (AEAD_AES_128_GCM & AEAD_AES_256_GCM SRTP whole packets)
//   * RFC 7714 §17.1 / §17.2 / §17.3 / §17.4 (AEAD_AES_128_GCM & AEAD_AES_256_GCM SRTCP)
//   * RFC 3711 Appendix B.2 (AES-CM keystream) & Appendix B.3 (SRTP key derivation)
//   * ROC rollover, replay window rejection, forged tag rejection.
#include "core/bits.h"
#include "core/cast/srtp_math.h"
#include "net/srtp_session.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

using namespace satellite::net;
using namespace satellite::cast;

namespace {

std::vector<uint8_t> fromHex(std::string_view hex) {
    std::vector<uint8_t> out;
    uint8_t cur = 0;
    bool high = true;
    for (const char c : hex) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        uint8_t nib = 0;
        if (c >= '0' && c <= '9') {
            nib = static_cast<uint8_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nib = static_cast<uint8_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            nib = static_cast<uint8_t>(c - 'A' + 10);
        } else {
            EXPECT(false);
            return {};
        }
        if (high) {
            cur = static_cast<uint8_t>(nib << 4U);
        } else {
            cur = static_cast<uint8_t>(cur | nib);
            out.push_back(cur);
        }
        high = !high;
    }
    EXPECT(high);
    return out;
}

SrtpDerivedKeys makeGcmSessionKeys(SrtpProfile profile, std::span<const uint8_t> key,
                                   std::span<const uint8_t> salt) {
    SrtpDerivedKeys k;
    k.profile = profile;
    k.keyLen = key.size();
    k.saltLen = salt.size();
    std::copy(key.begin(), key.end(), k.rtpKey.begin());
    std::copy(salt.begin(), salt.end(), k.rtpSalt.begin());
    std::copy(key.begin(), key.end(), k.rtcpKey.begin());
    std::copy(salt.begin(), salt.end(), k.rtcpSalt.begin());
    return k;
}

void testRfc7714SrtpVectors() {
    TEST("rfc7714_section16_srtp_aes128_and_aes256_gcm");
    const auto rtpPlain = fromHex("8040f17b 8041f8d3 5501a0b2 47616c6c"
                                  "69612065 7374206f 6d6e6973 20646976"
                                  "69736120 696e2070 61727465 73207472"
                                  "6573");
    const auto salt = fromHex("51756964 2070726f 2071756f");
    const auto key128 = fromHex("00010203 04050607 08090a0b 0c0d0e0f");
    const auto key256 = fromHex("00010203 04050607 08090a0b 0c0d0e0f"
                                "10111213 14151617 18191a1b 1c1d1e1f");

    // RFC 7714 §16.1.1 / §16.1.2: AEAD_AES_128_GCM
    const auto expected128 = fromHex("8040f17b 8041f8d3 5501a0b2 f24de3a3"
                                     "fb34de6c acba861c 9d7e4bca be633bd5"
                                     "0d294e6f 42a5f47a 51c7d19b 36de3adf"
                                     "8833899d 7f27beb1 6a9152cf 765ee439"
                                     "0cce");
    const auto k128 = makeGcmSessionKeys(SrtpProfile::Aes128Gcm, key128, salt);
    auto seal128 = SrtpSession::fromDerivedKeys(k128, SrtpSession::Direction::Protect);
    auto open128 = SrtpSession::fromDerivedKeys(k128, SrtpSession::Direction::Unprotect);
    EXPECT(seal128 != nullptr && open128 != nullptr);
    if (!seal128 || !open128) return;

    std::vector<uint8_t> buf(rtpPlain.size() + SRTP_GCM_TAG_BYTES, 0);
    std::copy(rtpPlain.begin(), rtpPlain.end(), buf.begin());
    const size_t n128 = seal128->protectRtpWithRoc(buf, rtpPlain.size(), 0);
    EXPECT_EQ(n128, expected128.size());
    EXPECT(buf == expected128);

    const size_t dec128 = open128->unprotectRtp(buf, n128);
    EXPECT_EQ(dec128, rtpPlain.size());
    EXPECT(std::equal(rtpPlain.begin(), rtpPlain.end(), buf.begin()));

    // RFC 7714 §16.2.1 / §16.2.2: AEAD_AES_256_GCM
    const auto expected256 = fromHex("8040f17b 8041f8d3 5501a0b2 32b1de78"
                                     "a822fe12 ef9f78fa 332e33aa b1801238"
                                     "9a58e2f3 b50b2a02 76ffae0f 1ba63799"
                                     "b87b7aa3 db36dfff d6b0f9bb 7878d7a7"
                                     "6c13");
    const auto k256 = makeGcmSessionKeys(SrtpProfile::Aes256Gcm, key256, salt);
    auto seal256 = SrtpSession::fromDerivedKeys(k256, SrtpSession::Direction::Protect);
    auto open256 = SrtpSession::fromDerivedKeys(k256, SrtpSession::Direction::Unprotect);
    EXPECT(seal256 != nullptr && open256 != nullptr);
    if (!seal256 || !open256) return;

    std::copy(rtpPlain.begin(), rtpPlain.end(), buf.begin());
    const size_t n256 = seal256->protectRtpWithRoc(buf, rtpPlain.size(), 0);
    EXPECT_EQ(n256, expected256.size());
    EXPECT(buf == expected256);

    const size_t dec256 = open256->unprotectRtp(buf, n256);
    EXPECT_EQ(dec256, rtpPlain.size());
    EXPECT(std::equal(rtpPlain.begin(), rtpPlain.end(), buf.begin()));
}

void testRfc7714SrtcpVectors() {
    TEST("rfc7714_section17_srtcp_aes128_and_aes256_gcm");
    const auto rtcpPlain = fromHex("81c8000d 4d617273 4e545031 4e545032"
                                   "52545020 0000042a 0000e930 4c756e61"
                                   "deadbeef deadbeef deadbeef deadbeef"
                                   "deadbeef");
    const auto salt = fromHex("51756964 2070726f 2071756f");
    const auto key128 = fromHex("00010203 04050607 08090a0b 0c0d0e0f");
    const auto key256 = fromHex("00010203 04050607 08090a0b 0c0d0e0f"
                                "10111213 14151617 18191a1b 1c1d1e1f");
    constexpr uint32_t IDX = 0x000005d4U;

    // §17.1: AEAD_AES_128_GCM encrypted + tagged (E=1)
    const auto exp171 = fromHex("81c8000d 4d617273 63e94885 dcdab67c"
                                "a727d766 2f6b7e99 7ff5c0f7 6c06f32d"
                                "c676a5f1 730d6fda 4ce09b46 86303ded"
                                "0bb9275b c84aa458 96cf4d2f c5abf872"
                                "45d9eade 800005d4");
    const auto k128 = makeGcmSessionKeys(SrtpProfile::Aes128Gcm, key128, salt);
    auto seal128 = SrtpSession::fromDerivedKeys(k128, SrtpSession::Direction::Protect);
    auto open128 = SrtpSession::fromDerivedKeys(k128, SrtpSession::Direction::Unprotect);
    EXPECT(seal128 != nullptr && open128 != nullptr);
    if (!seal128 || !open128) return;

    std::vector<uint8_t> buf(rtcpPlain.size() + SRTP_GCM_TAG_BYTES + SRTCP_INDEX_BYTES, 0);
    std::copy(rtcpPlain.begin(), rtcpPlain.end(), buf.begin());
    const size_t n171 = seal128->protectRtcpWithIndex(buf, rtcpPlain.size(), IDX, true);
    EXPECT_EQ(n171, exp171.size());
    EXPECT(buf == exp171);
    EXPECT_EQ(open128->unprotectRtcp(buf, n171), rtcpPlain.size());
    EXPECT(std::equal(rtcpPlain.begin(), rtcpPlain.end(), buf.begin()));

    // §17.2: AEAD_AES_256_GCM encrypted + tagged (E=1)
    const auto exp172 = fromHex("81c8000d 4d617273 d50ae4d1 f5ce5d30"
                                "4ba297e4 7d470c28 2c3ece5d bffe0a50"
                                "a2eaa5c1 110555be 8415f658 c61de047"
                                "6f1b6fad 1d1eb30c 4446839f 57ff6f6c"
                                "b26ac3be 800005d4");
    const auto k256 = makeGcmSessionKeys(SrtpProfile::Aes256Gcm, key256, salt);
    auto seal256 = SrtpSession::fromDerivedKeys(k256, SrtpSession::Direction::Protect);
    auto open256 = SrtpSession::fromDerivedKeys(k256, SrtpSession::Direction::Unprotect);
    EXPECT(seal256 != nullptr && open256 != nullptr);
    if (!seal256 || !open256) return;

    std::copy(rtcpPlain.begin(), rtcpPlain.end(), buf.begin());
    const size_t n172 = seal256->protectRtcpWithIndex(buf, rtcpPlain.size(), IDX, true);
    EXPECT_EQ(n172, exp172.size());
    EXPECT(buf == exp172);
    EXPECT_EQ(open256->unprotectRtcp(buf, n172), rtcpPlain.size());
    EXPECT(std::equal(rtcpPlain.begin(), rtcpPlain.end(), buf.begin()));

    // §17.3: AEAD_AES_128_GCM tagged-only (E=0)
    const auto exp173 = fromHex("81c8000d 4d617273 4e545031 4e545032"
                                "52545020 0000042a 0000e930 4c756e61"
                                "deadbeef deadbeef deadbeef deadbeef"
                                "deadbeef 841dd968 3dd78ec9 2ae58790"
                                "125f62b3 000005d4");
    auto open128E0 = SrtpSession::fromDerivedKeys(k128, SrtpSession::Direction::Unprotect);
    EXPECT(open128E0 != nullptr);
    if (!open128E0) return;
    std::copy(rtcpPlain.begin(), rtcpPlain.end(), buf.begin());
    const size_t n173 = seal128->protectRtcpWithIndex(buf, rtcpPlain.size(), IDX, false);
    EXPECT_EQ(n173, exp173.size());
    EXPECT(buf == exp173);
    EXPECT_EQ(open128E0->unprotectRtcp(buf, n173), rtcpPlain.size());
    EXPECT(std::equal(rtcpPlain.begin(), rtcpPlain.end(), buf.begin()));

    // §17.4: AEAD_AES_256_GCM tagged-only (E=0)
    const auto exp174 = fromHex("81c8000d 4d617273 4e545031 4e545032"
                                "52545020 0000042a 0000e930 4c756e61"
                                "deadbeef deadbeef deadbeef deadbeef"
                                "deadbeef 91db4afb feee5a97 8fab4393"
                                "ed2615fe 000005d4");
    auto open256E0 = SrtpSession::fromDerivedKeys(k256, SrtpSession::Direction::Unprotect);
    EXPECT(open256E0 != nullptr);
    if (!open256E0) return;
    std::copy(exp174.begin(), exp174.end(), buf.begin());
    EXPECT_EQ(open256E0->unprotectRtcp(buf, exp174.size()), rtcpPlain.size());
    EXPECT(std::equal(rtcpPlain.begin(), rtcpPlain.end(), buf.begin()));
}

void testRfc3711AppendixB2AndB3() {
    TEST("rfc3711_appendix_b2_keystream_and_b3_kdf");
    // RFC 3711 Appendix B.3: key derivation for AES_128_CM_HMAC_SHA1_80.
    const auto masterKey = fromHex("E1F97A0D3E018BE0D64FA32C06DE4139");
    const auto masterSalt = fromHex("0EC675AD498AFEEBB6960B3AABE6");
    const auto expEncr = fromHex("C61E7A93744F39EE10734AFE3FF7A087");
    const auto expSalt = fromHex("30CBBC08863D8C85D49DB34A9AE1");
    const auto expAuth94 = fromHex("CEBE321F6FF7716B6FD4AB49AF256A15"
                                   "6D38BAA48F0A0ACF3C34E2359E6CDBCE"
                                   "E049646C43D9327AD175578EF7227098"
                                   "6371C10C9A369AC2F94A8C5FBCDDDC25"
                                   "6D6E919A48B610EF17C2041E47403576"
                                   "6B68642C59BBFC2F34DB60DBDFB2");

    const auto derived = deriveSrtpSessionKeys(SrtpProfile::Aes128CmSha1_80, masterKey, masterSalt);
    EXPECT(derived.has_value());
    if (!derived) return;
    EXPECT(std::equal(expEncr.begin(), expEncr.end(), derived->rtpKey.begin()));
    EXPECT(std::equal(expSalt.begin(), expSalt.end(), derived->rtpSalt.begin()));
    EXPECT(std::equal(derived->rtpAuthKey.begin(), derived->rtpAuthKey.end(), expAuth94.begin()));

    std::vector<uint8_t> auth94(94, 0);
    EXPECT(
        srtpAesCmPrf(SrtpProfile::Aes128CmSha1_80, masterKey, masterSalt, SRTP_LABEL_AUTH, auth94));
    EXPECT(auth94 == expAuth94);

    // RFC 3711 Appendix B.2: AES-CM keystream (first 3 blocks = 48 bytes).
    const auto sessKey = fromHex("2B7E151628AED2A6ABF7158809CF4F3C");
    const auto sessSalt = fromHex("F0F1F2F3F4F5F6F7F8F9FAFBFCFD");
    const auto expStream = fromHex("E03EAD0935C95E80E166B16DD92B4EB4"
                                   "D23513162B02D0F72A43A2FE4A5F97AB"
                                   "41E95B3BB0A2E8DD477901E4FCA894C0");
    SrtpDerivedKeys b2;
    b2.profile = SrtpProfile::Aes128CmSha1_80;
    b2.keyLen = 16;
    b2.saltLen = 14;
    std::copy(sessKey.begin(), sessKey.end(), b2.rtpKey.begin());
    std::copy(sessSalt.begin(), sessSalt.end(), b2.rtpSalt.begin());
    std::copy(sessKey.begin(), sessKey.end(), b2.rtcpKey.begin());
    std::copy(sessSalt.begin(), sessSalt.end(), b2.rtcpSalt.begin());

    auto sealer = SrtpSession::fromDerivedKeys(b2, SrtpSession::Direction::Protect);
    EXPECT(sealer != nullptr);
    if (!sealer) return;
    // 12-byte RTP header with seq=0, ssrc=0 + 48 zero payload bytes -> encrypted payload ==
    // keystream!
    std::vector<uint8_t> pkt(12 + 48 + SRTP_CM_TAG_BYTES, 0);
    pkt[0] = 0x80;
    const size_t n = sealer->protectRtpWithRoc(pkt, 12 + 48, 0);
    EXPECT_EQ(n, pkt.size());
    EXPECT(std::equal(expStream.begin(), expStream.end(), pkt.begin() + 12));
}

void testRocRolloverReplayAndForgery() {
    TEST("roc_rollover_replay_and_forged_tag_rejection");
    const auto key = fromHex("000102030405060708090a0b0c0d0e0f");
    const auto salt12 = fromHex("517569642070726f2071756f");
    const auto salt14 = fromHex("0ec675ad498afeebb6960b3aabe6");

    const auto runSuite = [&](SrtpProfile profile, std::span<const uint8_t> salt) {
        auto tx = SrtpSession::create(profile, key, salt, SrtpSession::Direction::Protect);
        auto rx = SrtpSession::create(profile, key, salt, SrtpSession::Direction::Unprotect);
        EXPECT(tx != nullptr && rx != nullptr);
        if (!tx || !rx) return;

        // Walk seq across 16-bit rollover: 65534 -> 65535 -> 0 -> 1.
        uint32_t lastRoc = 0;
        std::array<uint8_t, 64> savedPkt{};
        size_t savedLen = 0;
        for (const uint16_t seq : {uint16_t{65534}, uint16_t{65535}, uint16_t{0}, uint16_t{1}}) {
            std::array<uint8_t, 64> buf{};
            buf[0] = 0x80;
            buf[1] = 96;
            satellite::bits::storeBe16(buf.data() + 2, seq);
            satellite::bits::storeBe32(buf.data() + 4, 90'000);
            satellite::bits::storeBe32(buf.data() + 8, 0x12345678U);
            buf[12] = 0x65;
            buf[13] = static_cast<uint8_t>(seq & 0xFFU);

            const size_t n = tx->protectRtp(buf, 14, &lastRoc);
            EXPECT(n > 14);
            EXPECT_EQ(lastRoc, seq < 10 ? uint32_t{1} : uint32_t{0});

            if (seq == 0) {
                savedPkt = buf;
                savedLen = n;
            }
            // Forged tag must fail without advancing replay window.
            std::array<uint8_t, 64> forged = buf;
            forged[n - 1] ^= 0x01U;
            EXPECT_EQ(rx->unprotectRtp(forged, n), size_t{0});

            // Genuine packet still opens cleanly.
            EXPECT_EQ(rx->unprotectRtp(buf, n), size_t{14});
            EXPECT_EQ(buf[12], uint8_t{0x65});
            EXPECT_EQ(buf[13], static_cast<uint8_t>(seq & 0xFFU));
        }
        // Replay of seq=0 (ROC=1) must be refused.
        EXPECT_EQ(rx->unprotectRtp(savedPkt, savedLen), size_t{0});

        // SRTCP protect/unprotect, forgery, and replay rejection.
        std::array<uint8_t, 64> rtcp = {0x80, 200, 0, 6, 0x12, 0x34, 0x56, 0x78,
                                        1,    2,   3, 4, 5,    6,    7,    8};
        const size_t rn = tx->protectRtcp(rtcp, 16);
        EXPECT(rn > 16);
        std::array<uint8_t, 64> rtcpReplay = rtcp;
        std::array<uint8_t, 64> rtcpForged = rtcp;
        rtcpForged[9] ^= 0x80U;
        EXPECT_EQ(rx->unprotectRtcp(rtcpForged, rn), size_t{0});
        EXPECT_EQ(rx->unprotectRtcp(rtcp, rn), size_t{16});
        EXPECT_EQ(rtcp[8], uint8_t{1});
        EXPECT_EQ(rtcp[15], uint8_t{8});
        // Replay of same SRTCP index 0 must be refused.
        EXPECT_EQ(rx->unprotectRtcp(rtcpReplay, rn), size_t{0});
    };

    runSuite(SrtpProfile::Aes128Gcm, salt12);
    runSuite(SrtpProfile::Aes128CmSha1_80, salt14);
}

} // namespace

int main() {
    return satellite::test::runMain("test_srtp", [] {
        testRfc7714SrtpVectors();
        testRfc7714SrtcpVectors();
        testRfc3711AppendixB2AndB3();
        testRocRolloverReplayAndForgery();
    });
}
