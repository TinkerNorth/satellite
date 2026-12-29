// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/bits.h"
#include "core/byte_order.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// Lowercase, high nibble first: byte for byte what printf's %02x writes.
inline constexpr char HEX_DIGITS[] = "0123456789abcdef";
inline constexpr char HEX_DIGITS_UPPER[] = "0123456789ABCDEF";

inline void appendHexByte(std::string& out, uint8_t byte) {
    out.push_back(HEX_DIGITS[satellite::bits::highNibble(byte)]);
    out.push_back(HEX_DIGITS[satellite::bits::lowNibble(byte)]);
}

inline std::string hexEncode(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) appendHexByte(out, data[i]);
    return out;
}

// The form a MAC address is written in: "02:53:41:54:00:0c" with ':'.
inline std::string hexEncodeSeparated(const uint8_t* data, size_t len, char separator) {
    std::string out;
    out.reserve(len * 3);
    for (size_t i = 0; i < len; i++) {
        if (i != 0) out.push_back(separator);
        appendHexByte(out, data[i]);
    }
    return out;
}

// A 32-bit value as the hex of its big-endian bytes, the order the wire carries
// a session token in: the same eight digits printf's %08x writes.
inline std::string hexEncodeBE32(uint32_t value) {
    uint8_t bytes[sizeof(uint32_t)];
    satellite::writeBE32(bytes, value);
    return hexEncode(bytes, sizeof(bytes));
}

inline std::string hexEncodeSeparatedUpper(std::span<const uint8_t> data, char separator) {
    std::string out;
    out.reserve(data.size() * 3U);
    for (size_t i = 0; i < data.size(); ++i) {
        if (i != 0U) out.push_back(separator);
        out.push_back(HEX_DIGITS_UPPER[satellite::bits::highNibble(data[i])]);
        out.push_back(HEX_DIGITS_UPPER[satellite::bits::lowNibble(data[i])]);
    }
    return out;
}

inline std::optional<uint8_t> hexDecodeByte(std::string_view twoChars) noexcept {
    if (twoChars.size() != 2U) return std::nullopt;
    auto nibble = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    const int hi = nibble(twoChars[0]);
    const int lo = nibble(twoChars[1]);
    if (hi < 0 || lo < 0) return std::nullopt;
    return satellite::bits::fromNibbles(static_cast<uint8_t>(hi), static_cast<uint8_t>(lo));
}

inline bool hexDecode(std::string_view hex, std::span<uint8_t> out) noexcept {
    if (hex.size() != out.size() * 2U) return false;
    for (size_t i = 0; i < out.size(); ++i) {
        const auto byte = hexDecodeByte(std::string_view(hex.data() + i * 2U, 2U));
        if (!byte) return false;
        out[i] = *byte;
    }
    return true;
}
