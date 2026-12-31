// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared by the media lane's suites: the vectors' bytes, and the half of the
// parity code only a receiver needs.
#pragma once

#include "core/screen/frame_parity.h"
#include "core/screen/shard_plan.h"
#include "test_util.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace satellite::screen::test {

using Bytes = std::vector<uint8_t>;

inline Bytes fromHex(std::string_view hex) {
    const auto nibble = [](char c) {
        return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    Bytes out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(bits::fromNibbles(nibble(hex[i]), nibble(hex[i + 1])));
    }
    return out;
}

// The value a test goes on with; a missing one is a failure, and an empty value.
template <typename T> T need(const std::optional<T>& value) {
    EXPECT(value.has_value());
    return value.value_or(T{});
}

// The vectors' data: byte(i) = (i*131 + (i>>8)*17 + seed) & 0xFF. Each from the one before: of the
// products MSVC makes what scripts/check_sse_avx_mixing.py is about.
inline void fillPattern(Bytes& out, size_t length, uint32_t seed) {
    out.resize(length);
    auto value = static_cast<uint8_t>(seed);
    for (size_t i = 0; i < length; i++) {
        out[i] = value;
        value = static_cast<uint8_t>(value + (i % 256 == 255 ? 131 + 17 : 131));
    }
}

inline Bytes pattern(size_t length, uint32_t seed) {
    Bytes out;
    fillPattern(out, length, seed);
    return out;
}

// Rebuilds a block of `dataShards` from any that many of its shards, by Gaussian
// elimination over the rows that stand in for the missing data. Every shard given
// is `shardBytes` long. Nothing when there are too few.
inline std::optional<std::vector<Bytes>>
rebuildBlock(uint32_t dataShards, uint32_t shardBytes, const std::map<uint32_t, Bytes>& data,
             const std::map<uint32_t, Bytes>& parity,
             GfMultiplyAdd multiplyAdd = gfMultiplyAddScalar) {
    std::vector<uint32_t> missing;
    for (uint32_t p = 0; p < dataShards; p++) {
        if (!data.contains(p)) missing.push_back(p);
    }
    if (parity.size() < missing.size()) return std::nullopt;

    // One equation per missing shard: coefficients of the unknowns, and the parity
    // with every known shard taken out of it.
    std::vector<std::pair<Bytes, Bytes>> rows;
    for (const auto& [row, shard] : parity) {
        if (rows.size() == missing.size()) break;
        Bytes right = shard;
        for (const auto& [position, known] : data) {
            multiplyAdd(right.data(), known.data(), shardBytes, parityCoefficient(row, position));
        }
        Bytes left;
        for (const uint32_t p : missing) left.push_back(parityCoefficient(row, p));
        rows.emplace_back(std::move(left), std::move(right));
    }

    const auto scale = [](Bytes& bytes, uint8_t factor) {
        for (uint8_t& b : bytes) b = gfMultiply(b, factor);
    };
    for (size_t pivot = 0; pivot < rows.size(); pivot++) {
        size_t from = pivot;
        while (from < rows.size() && rows[from].first[pivot] == 0) from++;
        if (from == rows.size()) return std::nullopt;
        std::swap(rows[pivot], rows[from]);
        const uint8_t inverse = gfInverse(rows[pivot].first[pivot]);
        scale(rows[pivot].first, inverse);
        scale(rows[pivot].second, inverse);
        for (size_t other = 0; other < rows.size(); other++) {
            const uint8_t factor = rows[other].first[pivot];
            if (other == pivot || factor == 0) continue;
            multiplyAdd(rows[other].first.data(), rows[pivot].first.data(), missing.size(), factor);
            multiplyAdd(rows[other].second.data(), rows[pivot].second.data(), shardBytes, factor);
        }
    }

    std::vector<Bytes> out(dataShards);
    for (const auto& [position, shard] : data) out[position] = shard;
    for (size_t i = 0; i < missing.size(); i++) out[missing[i]] = rows[i].second;
    return out;
}

} // namespace satellite::screen::test
