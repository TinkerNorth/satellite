// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/stun_wire.h"

#include "core/bits.h"
#include "core/cast/sha1_hmac.h"

#include <algorithm>
#include <array>

namespace satellite::cast {

namespace {

constexpr uint16_t ATTR_USERNAME = 0x0006U;
constexpr uint16_t ATTR_MESSAGE_INTEGRITY = 0x0008U;
constexpr uint16_t ATTR_XOR_MAPPED_ADDRESS = 0x0020U;
constexpr uint16_t ATTR_PRIORITY = 0x0024U;
constexpr uint16_t ATTR_USE_CANDIDATE = 0x0025U;
constexpr uint16_t ATTR_SOFTWARE = 0x8022U;
constexpr uint16_t ATTR_FINGERPRINT = 0x8028U;
constexpr uint16_t ATTR_ICE_CONTROLLED = 0x8029U;
constexpr uint16_t ATTR_ICE_CONTROLLING = 0x802AU;
constexpr uint16_t COMPREHENSION_OPTIONAL_BIT = 0x8000U;
constexpr uint32_t FINGERPRINT_XOR = 0x5354554EU;
constexpr uint16_t COOKIE_HIGH_16 = 0x2112U;
constexpr size_t ATTR_HEADER_BYTES = 4;
constexpr size_t INTEGRITY_ATTR_TOTAL = ATTR_HEADER_BYTES + SHA1_DIGEST_BYTES;
constexpr size_t FINGERPRINT_ATTR_TOTAL = ATTR_HEADER_BYTES + 4;
constexpr size_t XOR_MAPPED_IPV4_VALUE_BYTES = 8;

constexpr size_t paddedLength(size_t length) noexcept { return (length + 3U) & ~size_t{3U}; }

std::span<const uint8_t> asBytes(std::string_view text) noexcept {
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// Compute HMAC-SHA1 over a STUN message prefix with header length temporarily adjusted to
// `adjustedBodyLength` (RFC 5389 §15.4).
Sha1Digest computeStunIntegrity(std::span<const uint8_t> prefix, uint16_t adjustedBodyLength,
                                std::string_view password) noexcept {
    std::array<uint8_t, STUN_HEADER_BYTES> header{};
    std::copy_n(prefix.data(), STUN_HEADER_BYTES, header.data());
    bits::storeBe16(header.data() + 2, adjustedBodyLength);
    const HmacSha1Key key(asBytes(password));
    return key.mac(header, prefix.subspan(STUN_HEADER_BYTES));
}

bool isKnownRequiredAttr(uint16_t type) noexcept {
    return type == ATTR_USERNAME || type == ATTR_MESSAGE_INTEGRITY || type == ATTR_PRIORITY ||
           type == ATTR_USE_CANDIDATE;
}

} // namespace

std::optional<StunBindingRequest> parseStunBindingRequest(std::span<const uint8_t> datagram,
                                                          std::string_view expectedUsername,
                                                          std::string_view password) noexcept {
    if (datagram.size() < STUN_HEADER_BYTES) return std::nullopt;
    const uint16_t type = bits::loadBe16(datagram.data());
    if (type != STUN_BINDING_REQUEST) return std::nullopt;
    const uint16_t bodyLen = bits::loadBe16(datagram.data() + 2);
    if ((bits::u32(bodyLen) & 3U) != 0U || STUN_HEADER_BYTES + bodyLen != datagram.size()) {
        return std::nullopt;
    }
    if (bits::loadBe32(datagram.data() + 4) != STUN_MAGIC_COOKIE) return std::nullopt;

    StunBindingRequest out;
    std::copy_n(datagram.data() + 8, STUN_TRANSACTION_ID_BYTES, out.transactionId.data());

    bool sawUsername = false;
    bool sawIntegrity = false;
    bool sawFingerprint = false;
    size_t offset = STUN_HEADER_BYTES;
    while (offset < datagram.size()) {
        if (datagram.size() - offset < ATTR_HEADER_BYTES) return std::nullopt;
        const uint16_t attrType = bits::loadBe16(datagram.data() + offset);
        const uint16_t attrLen = bits::loadBe16(datagram.data() + offset + 2);
        const size_t padded = paddedLength(attrLen);
        if (datagram.size() - offset - ATTR_HEADER_BYTES < padded) return std::nullopt;
        const std::span<const uint8_t> value =
            datagram.subspan(offset + ATTR_HEADER_BYTES, attrLen);

        // RFC 5389 §15.5: FINGERPRINT MUST be the last attribute.
        if (sawFingerprint) return std::nullopt;
        // RFC 5389 §15.4: after MESSAGE-INTEGRITY, only FINGERPRINT may appear.
        if (sawIntegrity && attrType != ATTR_FINGERPRINT) return std::nullopt;

        if (attrType == ATTR_USERNAME) {
            if (sawUsername) return std::nullopt;
            if (value.size() != expectedUsername.size() ||
                !constantTimeEqual(value, asBytes(expectedUsername))) {
                return std::nullopt;
            }
            sawUsername = true;
        } else if (attrType == ATTR_PRIORITY) {
            if (attrLen != 4) return std::nullopt;
            out.priority = bits::loadBe32(value.data());
        } else if (attrType == ATTR_USE_CANDIDATE) {
            if (attrLen != 0) return std::nullopt;
            out.useCandidate = true;
        } else if (attrType == ATTR_MESSAGE_INTEGRITY) {
            if (attrLen != SHA1_DIGEST_BYTES) return std::nullopt;
            const auto adjustedLen =
                static_cast<uint16_t>((offset - STUN_HEADER_BYTES) + INTEGRITY_ATTR_TOTAL);
            const Sha1Digest expected =
                computeStunIntegrity(datagram.first(offset), adjustedLen, password);
            if (!constantTimeEqual(value, expected)) return std::nullopt;
            sawIntegrity = true;
        } else if (attrType == ATTR_FINGERPRINT) {
            if (attrLen != 4) return std::nullopt;
            const uint32_t expected = crc32(datagram.first(offset)) ^ FINGERPRINT_XOR;
            if (bits::loadBe32(value.data()) != expected) return std::nullopt;
            sawFingerprint = true;
            out.hasFingerprint = true;
        } else if (attrType == ATTR_ICE_CONTROLLED || attrType == ATTR_ICE_CONTROLLING) {
            if (attrLen != 8) return std::nullopt;
        } else if (!bits::anySet(attrType, COMPREHENSION_OPTIONAL_BIT) &&
                   !isKnownRequiredAttr(attrType)) {
            return std::nullopt;
        }
        offset += ATTR_HEADER_BYTES + padded;
    }

    if (!sawUsername || !sawIntegrity) return std::nullopt;
    return out;
}

size_t encodeStunBindingResponse(const StunTransactionId& transactionId,
                                 const screen::MediaAddress& mapped, std::string_view password,
                                 std::span<uint8_t> out, std::string_view software) noexcept {
    const size_t swTotal = software.empty() ? 0 : ATTR_HEADER_BYTES + paddedLength(software.size());
    const size_t mappedTotal = ATTR_HEADER_BYTES + XOR_MAPPED_IPV4_VALUE_BYTES;
    const size_t total =
        STUN_HEADER_BYTES + swTotal + mappedTotal + INTEGRITY_ATTR_TOTAL + FINGERPRINT_ATTR_TOTAL;
    if (out.size() < total) return 0;

    bits::storeBe16(out.data(), STUN_BINDING_SUCCESS);
    bits::storeBe32(out.data() + 4, STUN_MAGIC_COOKIE);
    std::copy(transactionId.begin(), transactionId.end(), out.data() + 8);

    size_t offset = STUN_HEADER_BYTES;
    if (!software.empty()) {
        bits::storeBe16(out.data() + offset, ATTR_SOFTWARE);
        bits::storeBe16(out.data() + offset + 2, static_cast<uint16_t>(software.size()));
        offset += ATTR_HEADER_BYTES;
        std::copy_n(reinterpret_cast<const uint8_t*>(software.data()), software.size(),
                    out.data() + offset);
        const size_t pad = paddedLength(software.size()) - software.size();
        std::fill_n(out.data() + offset + software.size(), pad, uint8_t{0x20});
        offset += software.size() + pad;
    }

    // XOR-MAPPED-ADDRESS (RFC 5389 §15.2). `mapped.ipv4` is already in network byte order.
    bits::storeBe16(out.data() + offset, ATTR_XOR_MAPPED_ADDRESS);
    bits::storeBe16(out.data() + offset + 2, XOR_MAPPED_IPV4_VALUE_BYTES);
    out[offset + 4] = 0x00U;
    out[offset + 5] = 0x01U; // IPv4
    bits::storeBe16(out.data() + offset + 6, bits::low16(bits::u32(mapped.port) ^ COOKIE_HIGH_16));
    // Convert network-order uint32_t bytes directly so byte order is explicit on every host.
    std::array<uint8_t, 4> addrBytes{};
    std::copy_n(reinterpret_cast<const uint8_t*>(&mapped.ipv4), 4, addrBytes.data());
    const uint32_t addrHostBe = bits::loadBe32(addrBytes.data());
    bits::storeBe32(out.data() + offset + 8, addrHostBe ^ STUN_MAGIC_COOKIE);
    offset += mappedTotal;

    const auto miBodyLen =
        static_cast<uint16_t>((offset - STUN_HEADER_BYTES) + INTEGRITY_ATTR_TOTAL);
    bits::storeBe16(out.data() + 2, miBodyLen);
    const Sha1Digest integrity = computeStunIntegrity(out.first(offset), miBodyLen, password);
    bits::storeBe16(out.data() + offset, ATTR_MESSAGE_INTEGRITY);
    bits::storeBe16(out.data() + offset + 2, static_cast<uint16_t>(SHA1_DIGEST_BYTES));
    std::copy(integrity.begin(), integrity.end(), out.data() + offset + ATTR_HEADER_BYTES);
    offset += INTEGRITY_ATTR_TOTAL;

    const auto fullBodyLen =
        static_cast<uint16_t>((offset - STUN_HEADER_BYTES) + FINGERPRINT_ATTR_TOTAL);
    bits::storeBe16(out.data() + 2, fullBodyLen);
    const uint32_t fp = crc32(out.first(offset)) ^ FINGERPRINT_XOR;
    bits::storeBe16(out.data() + offset, ATTR_FINGERPRINT);
    bits::storeBe16(out.data() + offset + 2, 4U);
    bits::storeBe32(out.data() + offset + ATTR_HEADER_BYTES, fp);
    offset += FINGERPRINT_ATTR_TOTAL;
    return offset;
}

} // namespace satellite::cast
