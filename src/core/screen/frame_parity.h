// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/screen/gf256.h"
#include "core/screen/shard_plan.h"

#include <cstdint>
#include <span>

namespace satellite::screen {

// Row r's coefficient for the data shard at `position` of a block. A block of k
// data shards has rows 0 to 255 - k, where the operand is never 0.
constexpr uint8_t parityCoefficient(uint32_t row, uint32_t position) noexcept {
    return gfInverse(bits::lowByte((255U - row) ^ position));
}

// Writes parity rows [firstRow, firstRow + rows.size()) of one block of `frame`:
// the first flight asks for rows from 0 and a repair for the rows after the
// newest one sent. Each output takes the plan's shardBytes. False, with nothing
// written, when the block, a row or an output's length does not fit the plan.
bool writeParityRows(const ShardPlan& plan, uint32_t block, uint32_t firstRow,
                     std::span<const uint8_t> frame, std::span<const std::span<uint8_t>> rows,
                     GfMultiplyAdd multiplyAdd) noexcept;

} // namespace satellite::screen
