// SPDX-License-Identifier: LGPL-3.0-or-later
// STUN wire format and ICE-lite peer state, proven against RFC 5769 test vectors
// and RFC 7675 consent rules.
#include "core/bits.h"
#include "core/cast/ice_lite.h"
#include "core/cast/sha1_hmac.h"
#include "core/cast/stun_wire.h"
#include "core/ipv4_util.h"
#include "test_util.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace satellite::cast;
using satellite::screen::MediaAddress;

namespace {

std::vector<uint8_t> fromHex(std::string_view hex) {
    std::vector<uint8_t> out;
    uint8_t byte = 0;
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
            byte = static_cast<uint8_t>(nib << 4U);
        } else {
            byte = static_cast<uint8_t>(byte | nib);
            out.push_back(byte);
        }
        high = !high;
    }
    EXPECT(high);
    return out;
}

// Build a valid Binding Request for ICE-lite state tests.
std::vector<uint8_t> makeBindingRequest(const StunTransactionId& txn, std::string_view username,
                                        std::string_view password, bool useCandidate,
                                        bool includeGoogAttr = false) {
    std::vector<uint8_t> out(STUN_HEADER_BYTES, 0);
    satellite::bits::storeBe16(out.data(), STUN_BINDING_REQUEST);
    satellite::bits::storeBe32(out.data() + 4, STUN_MAGIC_COOKIE);
    std::copy(txn.begin(), txn.end(), out.data() + 8);

    const auto addAttr = [&out](uint16_t type, std::span<const uint8_t> value) {
        const size_t base = out.size();
        const size_t padded = (value.size() + 3U) & ~size_t{3U};
        out.resize(base + 4 + padded, 0);
        satellite::bits::storeBe16(out.data() + base, type);
        satellite::bits::storeBe16(out.data() + base + 2, static_cast<uint16_t>(value.size()));
        std::copy(value.begin(), value.end(), out.data() + base + 4);
    };
    addAttr(0x0006U, {reinterpret_cast<const uint8_t*>(username.data()), username.size()});
    const std::array<uint8_t, 4> prio{0x6E, 0x00, 0x01, 0xFF};
    addAttr(0x0024U, prio);
    if (useCandidate) addAttr(0x0025U, {});
    if (includeGoogAttr) {
        const std::array<uint8_t, 4> goog{0x00, 0x01, 0x00, 0x02};
        addAttr(0xC057U, goog); // Chrome's comprehension-optional GOOG-NETWORK-INFO
    }

    const auto miBodyLen = static_cast<uint16_t>((out.size() - STUN_HEADER_BYTES) + 24);
    satellite::bits::storeBe16(out.data() + 2, miBodyLen);
    const Sha1Digest mi =
        hmacSha1({reinterpret_cast<const uint8_t*>(password.data()), password.size()}, out);
    addAttr(0x0008U, mi);

    const auto fullBodyLen = static_cast<uint16_t>((out.size() - STUN_HEADER_BYTES) + 8);
    satellite::bits::storeBe16(out.data() + 2, fullBodyLen);
    const uint32_t fp = crc32(out) ^ 0x5354554EU;
    std::array<uint8_t, 4> fpBytes{};
    satellite::bits::storeBe32(fpBytes.data(), fp);
    addAttr(0x8028U, fpBytes);
    return out;
}

void testRfc5769SampleRequest() {
    TEST("RFC 5769 section 2.1: authenticates sample STUN Binding Request");
    const std::vector<uint8_t> req = fromHex("00010058"
                                             "2112a442"
                                             "b7e7a701 bc34d686 fa87dfae"
                                             "80220010 5354554e 20746573 7420636c 69656e74"
                                             "00240004 6e0001ff"
                                             "80290008 932ff9b1 51263b36"
                                             "00060009 6576746a 3a683676 59202020"
                                             "00080014 9aeaa70c bfd8cb56 781ef2b5 b2d3f249 c1b571a2"
                                             "80280004 e57a3bcf");

    const auto parsed = parseStunBindingRequest(req, "evtj:h6vY", "VOkJxbRl1RmTxUk/WvJxBt");
    EXPECT(parsed.has_value());
    if (!parsed) return;
    const StunTransactionId expectedTxn = {0xB7, 0xE7, 0xA7, 0x01, 0xBC, 0x34,
                                           0xD6, 0x86, 0xFA, 0x87, 0xDF, 0xAE};
    EXPECT(parsed->transactionId == expectedTxn);
    EXPECT_EQ(parsed->priority, 0x6E0001FFU);
    EXPECT(!parsed->useCandidate);
    EXPECT(parsed->hasFingerprint);

    // Wrong password, wrong username, flipped integrity byte, flipped fingerprint byte all fail.
    EXPECT(!parseStunBindingRequest(req, "evtj:h6vY", "wrongPassword000000000").has_value());
    EXPECT(!parseStunBindingRequest(req, "other:h6vY", "VOkJxbRl1RmTxUk/WvJxBt").has_value());
    std::vector<uint8_t> badMi = req;
    badMi[req.size() - 12] ^= 0x01U;
    EXPECT(!parseStunBindingRequest(badMi, "evtj:h6vY", "VOkJxbRl1RmTxUk/WvJxBt").has_value());
    std::vector<uint8_t> badFp = req;
    badFp.back() ^= 0x01U;
    EXPECT(!parseStunBindingRequest(badFp, "evtj:h6vY", "VOkJxbRl1RmTxUk/WvJxBt").has_value());
}

void testRfc5769SampleIpv4Response() {
    TEST("RFC 5769 section 2.2: encodes byte-identical IPv4 Binding Success Response");
    const std::vector<uint8_t> expected =
        fromHex("0101003c"
                "2112a442"
                "b7e7a701 bc34d686 fa87dfae"
                "8022000b 74657374 20766563 746f7220"
                "00200008 0001a147 e112a643"
                "00080014 2b91f599 fd9e90c3 8c7489f9 2af9ba53 f06be7d7"
                "80280004 c07d4c96");

    const StunTransactionId txn = {0xB7, 0xE7, 0xA7, 0x01, 0xBC, 0x34,
                                   0xD6, 0x86, 0xFA, 0x87, 0xDF, 0xAE};
    const MediaAddress mapped{satellite::parseIPv4Nbo("192.0.2.1"), 32853};
    std::array<uint8_t, STUN_RESPONSE_MAX_BYTES> buf{};
    const size_t written =
        encodeStunBindingResponse(txn, mapped, "VOkJxbRl1RmTxUk/WvJxBt", buf, "test vector");
    EXPECT_EQ(written, expected.size());
    EXPECT(std::equal(expected.begin(), expected.end(), buf.begin()));
}

void testIceLiteNominationMigrationAndConsent() {
    TEST("ICE lite nominates on USE-CANDIDATE, follows peer migration, and enforces 30 s consent");
    IceLite ice("satUfrag", "satellitePassword0123456", "chromeUfrag");
    const MediaAddress first{satellite::parseIPv4Nbo("192.0.2.20"), 50001};
    const MediaAddress moved{satellite::parseIPv4Nbo("192.0.2.20"), 50002};
    const MediaAddress attacker{satellite::parseIPv4Nbo("192.0.2.99"), 60000};
    const StunTransactionId txn1 = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::array<uint8_t, STUN_RESPONSE_MAX_BYTES> resp{};

    // Non-nominated connectivity check answers STUN but does not nominate yet.
    const auto checkOnly =
        makeBindingRequest(txn1, "satUfrag:chromeUfrag", "satellitePassword0123456", false, true);
    const IceLite::Outcome r1 = ice.onBindingRequest(checkOnly, first, 1'000'000, resp);
    EXPECT(r1.valid && r1.responseBytes == 64 && !r1.nominatedChanged);
    EXPECT(!ice.nominated().has_value());
    EXPECT(!ice.acceptsPeer(first));

    // Nominated check adopts peer address.
    const auto nominate =
        makeBindingRequest(txn1, "satUfrag:chromeUfrag", "satellitePassword0123456", true, true);
    const IceLite::Outcome r2 = ice.onBindingRequest(nominate, first, 2'000'000, resp);
    EXPECT(r2.valid && r2.nominatedChanged && r2.responseBytes == 64);
    EXPECT(ice.acceptsPeer(first) && !ice.acceptsPeer(moved));

    // Forged check from another address does not move peer or refresh consent.
    const auto forged =
        makeBindingRequest(txn1, "satUfrag:chromeUfrag", "wrongPassword01234567890", true);
    const IceLite::Outcome rBad = ice.onBindingRequest(forged, attacker, 25'000'000, resp);
    EXPECT(!rBad.valid && rBad.responseBytes == 0);
    EXPECT(ice.acceptsPeer(first));
    EXPECT(!ice.consentExpired(31'999'999));
    EXPECT(ice.consentExpired(32'000'000));

    // Valid check from a migrated port updates peer and refreshes consent.
    const IceLite::Outcome rMove = ice.onBindingRequest(checkOnly, moved, 28'000'000, resp);
    EXPECT(rMove.valid && rMove.nominatedChanged);
    EXPECT(ice.acceptsPeer(moved) && !ice.acceptsPeer(first));
    EXPECT(!ice.consentExpired(57'999'999));
    EXPECT(ice.consentExpired(58'000'000));
}

} // namespace

int main() {
    return satellite::test::runMain("test_stun_ice", [] {
        testRfc5769SampleRequest();
        testRfc5769SampleIpv4Response();
        testIceLiteNominationMigrationAndConsent();
    });
}
