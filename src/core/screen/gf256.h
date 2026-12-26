// SPDX-License-Identifier: LGPL-3.0-or-later

// GF(2^8) with x^8+x^4+x^3+x^2+1 (0x11D), the field the parity shards are
// computed in (docs/contract.md, "Frames, shards and parity").
#pragma once

#include "core/bits.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace satellite::screen {

inline constexpr unsigned GF_POLYNOMIAL = 0x11D;
inline constexpr size_t GF_SIZE = 256;
inline constexpr size_t GF_ORDER = GF_SIZE - 1; // of the multiplicative group

struct GfLogTables {
    std::array<uint8_t, GF_SIZE> log{};
    std::array<uint8_t, GF_ORDER * 2> exp{}; // twice over, so a sum of logs needs no modulo
};

inline constexpr GfLogTables GF_LOG_TABLES = [] {
    GfLogTables t;
    unsigned x = 1;
    for (size_t i = 0; i < GF_ORDER; i++) {
        t.exp[i] = bits::lowByte(x);
        t.exp[i + GF_ORDER] = bits::lowByte(x);
        t.log[x] = static_cast<uint8_t>(i);
        x <<= 1U;
        if (x >= GF_SIZE) x ^= GF_POLYNOMIAL;
    }
    return t;
}();

constexpr uint8_t gfMultiply(uint8_t a, uint8_t b) noexcept {
    if (a == 0 || b == 0) return 0;
    return GF_LOG_TABLES.exp[size_t{GF_LOG_TABLES.log[a]} + GF_LOG_TABLES.log[b]];
}

// `a` is never 0: 0 has no inverse.
constexpr uint8_t gfInverse(uint8_t a) noexcept {
    return GF_LOG_TABLES.exp[GF_ORDER - GF_LOG_TABLES.log[a]];
}

// coefficient * x is low[x & 15] ^ high[x >> 4]: the shape a byte shuffle
// instruction looks up 16 or 32 at a time.
inline constexpr size_t GF_NIBBLES = 16;
struct GfNibbleTable {
    std::array<uint8_t, GF_NIBBLES> low;
    std::array<uint8_t, GF_NIBBLES> high;
};

inline constexpr std::array<GfNibbleTable, GF_SIZE> GF_NIBBLE_TABLES = [] {
    std::array<GfNibbleTable, GF_SIZE> tables{};
    for (size_t c = 0; c < GF_SIZE; c++) {
        for (size_t n = 0; n < GF_NIBBLES; n++) {
            tables[c].low[n] = gfMultiply(static_cast<uint8_t>(c), static_cast<uint8_t>(n));
            tables[c].high[n] =
                gfMultiply(static_cast<uint8_t>(c), static_cast<uint8_t>(n * GF_NIBBLES));
        }
    }
    return tables;
}();

// out[i] ^= coefficient * in[i] for `bytes` bytes. The ranges do not overlap.
using GfMultiplyAdd = void (*)(uint8_t* out, const uint8_t* in, size_t bytes,
                               uint8_t coefficient) noexcept;

inline void gfMultiplyAddScalar(uint8_t* out, const uint8_t* in, size_t bytes,
                                uint8_t coefficient) noexcept {
    const GfNibbleTable& table = GF_NIBBLE_TABLES[coefficient];
    for (size_t i = 0; i < bytes; i++) {
        out[i] = bits::lowByte(bits::u32(out[i]) ^ table.low[bits::lowNibble(in[i])] ^
                               table.high[bits::highNibble(in[i])]);
    }
}

} // namespace satellite::screen
