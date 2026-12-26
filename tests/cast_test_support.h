// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared by the suites of the Cast sender.
#pragma once

#include "core/bits.h"
#include "core/cast/cast_message.h"
#include "core/hex.h"
#include "test_util.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>

namespace satellite::cast::test {

// "08 00 12 01": pairs of lowercase digits, spaces where they help the reader.
inline Bytes fromHex(std::string_view text) {
    std::string digits;
    for (const char c : text) {
        if (c != ' ') digits.push_back(c);
    }
    const auto nibble = [](char c) {
        return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    Bytes out;
    out.reserve(digits.size() / 2);
    for (size_t i = 0; i + 1 < digits.size(); i += 2) {
        out.push_back(bits::fromNibbles(nibble(digits[i]), nibble(digits[i + 1])));
    }
    return out;
}

inline std::string toHex(ByteView bytes) { return hexEncode(bytes.data(), bytes.size()); }

inline Bytes bytesOf(std::string_view text) { return {text.begin(), text.end()}; }

inline Bytes operator+(const Bytes& a, const Bytes& b) {
    Bytes out = a;
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

// What a test stands on, such as its certificates or the device it talks to: without it there
// is nothing to go on with. For any thread, where EXPECT and its counters are the main one's.
inline void must(bool holds, const std::source_location where = std::source_location::current()) {
    if (holds) return;
    std::cerr << "  FAIL: this test cannot go on: " << where.file_name() << ":" << where.line()
              << "\n";
    std::abort();
}

// The value a test goes on with; a missing one is a failure, and an empty value.
template <typename T> T need(const std::optional<T>& value) {
    EXPECT(value.has_value());
    return value.value_or(T{});
}

} // namespace satellite::cast::test
