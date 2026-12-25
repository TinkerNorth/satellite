// SPDX-License-Identifier: LGPL-3.0-or-later

// STUN Binding Request parser and Binding Success Response encoder for ICE lite
// (RFC 5389, RFC 8445, verified against RFC 5769). Zero allocations, safe on hot threads.
#pragma once

#include "core/screen/media_address.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace satellite::cast {

inline constexpr size_t STUN_HEADER_BYTES = 20;
inline constexpr uint32_t STUN_MAGIC_COOKIE = 0x2112A442U;
inline constexpr uint16_t STUN_BINDING_REQUEST = 0x0001U;
inline constexpr uint16_t STUN_BINDING_SUCCESS = 0x0101U;
inline constexpr size_t STUN_TRANSACTION_ID_BYTES = 12;
// Binding Success Response with XOR-MAPPED-ADDRESS(12) + MI(24) + FINGERPRINT(8) = 64 bytes.
inline constexpr size_t STUN_RESPONSE_MAX_BYTES = 128;

using StunTransactionId = std::array<uint8_t, STUN_TRANSACTION_ID_BYTES>;

struct StunBindingRequest {
    StunTransactionId transactionId{};
    uint32_t priority = 0;
    bool useCandidate = false;
    bool hasFingerprint = false;
};

// Parses and authenticates a STUN Binding Request. Returns nothing if malformed,
// missing MESSAGE-INTEGRITY, username != expectedUsername, or integrity/fingerprint fails.
std::optional<StunBindingRequest> parseStunBindingRequest(std::span<const uint8_t> datagram,
                                                          std::string_view expectedUsername,
                                                          std::string_view password) noexcept;

// Encodes a STUN Binding Success Response (XOR-MAPPED-ADDRESS + MESSAGE-INTEGRITY +
// FINGERPRINT) into `out`. Optional `software` attribute is for RFC 5769 vector matching.
// Returns bytes written, or 0 if `out` is too small.
size_t encodeStunBindingResponse(const StunTransactionId& transactionId,
                                 const screen::MediaAddress& mapped, std::string_view password,
                                 std::span<uint8_t> out, std::string_view software = {}) noexcept;

} // namespace satellite::cast
