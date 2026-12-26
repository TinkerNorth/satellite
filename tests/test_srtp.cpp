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

void testLibsrtp2WholePacketVectors() {
    TEST("libsrtp2_2_7_0_whole_packet_master_key_vectors");
    const auto rtpPlain = fromHex("8040f17b8041f8d35501a0b247616c6c696120657374206f6d6e69732064"
                                  "697669736120696e207061727465732074726573");
    const auto rtcpPlain = fromHex("81c8000d4d6172734e5450314e545032525450200000042a0000e9304c75"
                                   "6e61deadbeefdeadbeefdeadbeefdeadbeefdeadbeef");

    const auto verifySuite = [&](SrtpProfile profile, std::string_view keyHex,
                                 std::string_view saltHex, std::string_view expSrtpHex,
                                 std::string_view expSrtcp1Hex, std::string_view expSrtcp2Hex) {
        const auto mk = fromHex(keyHex);
        const auto ms = fromHex(saltHex);
        const auto expSrtp = fromHex(expSrtpHex);
        const auto expSrtcp1 = fromHex(expSrtcp1Hex);
        const auto expSrtcp2 = fromHex(expSrtcp2Hex);

        auto tx = SrtpSession::create(profile, mk, ms, SrtpSession::Direction::Protect);
        auto rx = SrtpSession::create(profile, mk, ms, SrtpSession::Direction::Unprotect);
        EXPECT(tx != nullptr && rx != nullptr);
        if (!tx || !rx) return;

        std::vector<uint8_t> buf(rtpPlain.size() + SrtpSession::MAX_SRTP_OVERHEAD_BYTES, 0);
        std::copy(rtpPlain.begin(), rtpPlain.end(), buf.begin());
        const size_t nRtp = tx->protectRtp(buf, rtpPlain.size());
        EXPECT_EQ(nRtp, expSrtp.size());
        buf.resize(nRtp);
        EXPECT(buf == expSrtp);
        EXPECT_EQ(rx->unprotectRtp(buf, nRtp), rtpPlain.size());
        EXPECT(std::equal(rtpPlain.begin(), rtpPlain.end(), buf.begin()));

        std::vector<uint8_t> rbuf(rtcpPlain.size() + SrtpSession::MAX_SRTCP_OVERHEAD_BYTES, 0);
        std::copy(rtcpPlain.begin(), rtcpPlain.end(), rbuf.begin());
        const size_t n1 = tx->protectRtcpWithIndex(rbuf, rtcpPlain.size(), 1, true);
        EXPECT_EQ(n1, expSrtcp1.size());
        rbuf.resize(n1);
        EXPECT(rbuf == expSrtcp1);
        EXPECT_EQ(rx->unprotectRtcp(rbuf, n1), rtcpPlain.size());
        EXPECT(std::equal(rtcpPlain.begin(), rtcpPlain.end(), rbuf.begin()));

        rbuf.assign(rtcpPlain.size() + SrtpSession::MAX_SRTCP_OVERHEAD_BYTES, 0);
        std::copy(rtcpPlain.begin(), rtcpPlain.end(), rbuf.begin());
        const size_t n2 = tx->protectRtcpWithIndex(rbuf, rtcpPlain.size(), 2, true);
        EXPECT_EQ(n2, expSrtcp2.size());
        rbuf.resize(n2);
        EXPECT(rbuf == expSrtcp2);
        EXPECT_EQ(rx->unprotectRtcp(rbuf, n2), rtcpPlain.size());
        EXPECT(std::equal(rtcpPlain.begin(), rtcpPlain.end(), rbuf.begin()));
    };

    // Vectors from tests/fixtures/cast/srtp_libsrtp2_vectors.txt (libsrtp2 2.7.0).
    verifySuite(
        SrtpProfile::Aes128CmSha1_80, "e1f97a0d3e018be0d64fa32c06de4139",
        "0ec675ad498afeebb6960b3aabe6",
        "8040f17b8041f8d35501a0b246be74509aaa5ce4310b26d95e135249979cd7bc38109ee071f7bf3aa8495d6d"
        "d41778d02641cbe126523e4fe97e1d91",
        "81c8000d4d617273f2bb7b81f9b988034c297110352c53781268f3d76040350f49086b0a2297239aeebaf47f"
        "1a17638ae7a25bc880000001432cfe93cba0c4783d44",
        "81c8000d4d617273d18aeaa49b7d2328af0ca469937de516d9129776085ed80b12b5eaaf4a18a5056a234d35"
        "a1db7361880012058000000248ba2dd5b213f1ded8b4");

    verifySuite(
        SrtpProfile::Aes128Gcm, "000102030405060708090a0b0c0d0e0f", "517569642070726f2071756f",
        "8040f17b8041f8d35501a0b292cb0ecff0a0db188f7bff6b523933aacef8ae9585ed378a627836cb2d6a731d"
        "6c3490d925387db18c0661762d59e50ad553d241535a",
        "81c8000d4d6172736e525f96a03f0774056b3c595dc5fc69f9f17ef57a412beed41b52140f81a7b04c2c30f3"
        "a32afc8021dfbd46339c88a7f76cae84d03f3da7e4e1053a80000001",
        "81c8000d4d6172732a48d2aeafafdcf1cf025144a7338b55553b6e0811080effe35abcd0c12c3da3699ff54e"
        "8575bb1451b69854d2b2abbe8146b51518622d15bbb751ce80000002");

    verifySuite(
        SrtpProfile::Aes256Gcm, "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
        "517569642070726f2071756f",
        "8040f17b8041f8d35501a0b2df5b1e1f065082d0567f12496f9de28ac7f237738c1577d4f1a9f1b89420cd94"
        "a57fec994be3e31c8ef3a25e1890b801251d3e1293c7",
        "81c8000d4d61727382e8741a30d28f9fb257d16c53ce11eaa47d257c0ae25eb5f20e89591d532df8ecd98a53"
        "91cc446edd535fb3d8a79b042381a9af6ed2150d2665604380000001",
        "81c8000d4d6172731a793b93d6c51ee3c5c2da9c1a8845eab50432d6340d54148df3d1bcd5f2549efb370079"
        "a23ef0cfbd67be5179f071285a7e3dcb0f8077a54966525880000002");
}

void testRocZeroUnderflowPerSsrcSrtcpAndPreAuthSlotSafety() {
    TEST("estimate_srtp_index_does_not_underflow_at_roc_zero");
    const EstimatedSrtpIndex atZero = estimateSrtpIndex(40'000, 0, 10);
    EXPECT_EQ(atZero.roc, uint32_t{0});
    EXPECT_EQ(atZero.index, uint64_t{40'000});

    const EstimatedSrtpIndex prevRoc = estimateSrtpIndex(65'530, 1, 10);
    EXPECT_EQ(prevRoc.roc, uint32_t{0});
    EXPECT_EQ(prevRoc.index, uint64_t{65'530});

    const EstimatedSrtpIndex nextRoc = estimateSrtpIndex(10, 0, 65'530);
    EXPECT_EQ(nextRoc.roc, uint32_t{1});
    EXPECT_EQ(nextRoc.index, (uint64_t{1} << 16U) | 10U);

    TEST("srtcp_replay_window_is_per_ssrc_and_forged_packets_do_not_exhaust_slots");
    const auto key = fromHex("000102030405060708090a0b0c0d0e0f");
    const auto salt12 = fromHex("517569642070726f2071756f");
    const auto salt14 = fromHex("0ec675ad498afeebb6960b3aabe6");

    const auto runSuite = [&](SrtpProfile profile, std::span<const uint8_t> salt) {
        auto tx = SrtpSession::create(profile, key, salt, SrtpSession::Direction::Protect);
        auto rx = SrtpSession::create(profile, key, salt, SrtpSession::Direction::Unprotect);
        EXPECT(tx != nullptr && rx != nullptr);
        if (!tx || !rx) return;

        // Send 20 forged SRTP and 20 forged SRTCP packets with distinct SSRCs (> MAX_SSRCS = 8).
        for (uint32_t i = 0; i < 20; ++i) {
            const uint32_t fakeSsrc = 0xAA000000U + i;
            std::array<uint8_t, 64> forgedRtp{};
            forgedRtp[0] = 0x80;
            forgedRtp[1] = 96;
            satellite::bits::storeBe16(forgedRtp.data() + 2, static_cast<uint16_t>(i + 1));
            satellite::bits::storeBe32(forgedRtp.data() + 8, fakeSsrc);
            const size_t rtpTag =
                profile == SrtpProfile::Aes128CmSha1_80 ? SRTP_CM_TAG_BYTES : SRTP_GCM_TAG_BYTES;
            EXPECT_EQ(rx->unprotectRtp(forgedRtp, 16 + rtpTag), size_t{0});

            std::array<uint8_t, 64> forgedRtcp{};
            forgedRtcp[0] = 0x80;
            forgedRtcp[1] = 200;
            forgedRtcp[3] = 3;
            satellite::bits::storeBe32(forgedRtcp.data() + 4, fakeSsrc);
            const size_t rtcpOverhead = rtpTag + SRTCP_INDEX_BYTES;
            EXPECT_EQ(rx->unprotectRtcp(forgedRtcp, 16 + rtcpOverhead), size_t{0});
        }

        // Genuine SRTP packet on a fresh SSRC must still succeed (no slots consumed by forgeries).
        std::array<uint8_t, 64> rtp{};
        rtp[0] = 0x80;
        rtp[1] = 96;
        satellite::bits::storeBe16(rtp.data() + 2, 1);
        satellite::bits::storeBe32(rtp.data() + 8, 0x11223344U);
        rtp[12] = 0x65;
        rtp[13] = 0x42;
        const size_t rtpLen = tx->protectRtp(rtp, 14);
        EXPECT(rtpLen > 14);
        EXPECT_EQ(rx->unprotectRtp(rtp, rtpLen), size_t{14});
        EXPECT_EQ(rtp[13], uint8_t{0x42});

        // Two distinct RTCP sender SSRCs both starting at SRTCP index 0 must both succeed,
        // while replaying index 0 on either SSRC is rejected.
        const auto makeRtcp = [](uint32_t ssrc, uint8_t payloadByte) {
            std::array<uint8_t, 64> buf = {0x80,        201, 0, 3, 0, 0, 0, 0,
                                           payloadByte, 2,   3, 4, 5, 6, 7, 8};
            satellite::bits::storeBe32(buf.data() + 4, ssrc);
            return buf;
        };

        auto a0 = makeRtcp(0x10101010U, 0xA0);
        const size_t a0Len = tx->protectRtcpWithIndex(a0, 16, 0, true);
        auto a0Replay = a0;
        auto a1 = makeRtcp(0x10101010U, 0xA1);
        const size_t a1Len = tx->protectRtcpWithIndex(a1, 16, 1, true);

        auto b0 = makeRtcp(0x20202020U, 0xB0);
        const size_t b0Len = tx->protectRtcpWithIndex(b0, 16, 0, true);
        auto b0Replay = b0;
        auto b1 = makeRtcp(0x20202020U, 0xB1);
        const size_t b1Len = tx->protectRtcpWithIndex(b1, 16, 1, true);

        EXPECT_EQ(rx->unprotectRtcp(a0, a0Len), size_t{16});
        EXPECT_EQ(a0[8], uint8_t{0xA0});
        EXPECT_EQ(rx->unprotectRtcp(a1, a1Len), size_t{16});
        EXPECT_EQ(a1[8], uint8_t{0xA1});
        EXPECT_EQ(rx->unprotectRtcp(b0, b0Len), size_t{16});
        EXPECT_EQ(b0[8], uint8_t{0xB0});
        EXPECT_EQ(rx->unprotectRtcp(b1, b1Len), size_t{16});
        EXPECT_EQ(b1[8], uint8_t{0xB1});

        EXPECT_EQ(rx->unprotectRtcp(a0Replay, a0Len), size_t{0});
        EXPECT_EQ(rx->unprotectRtcp(b0Replay, b0Len), size_t{0});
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
        testLibsrtp2WholePacketVectors();
        testRocZeroUnderflowPerSsrcSrtcpAndPreAuthSlotSafety();
    });
}
