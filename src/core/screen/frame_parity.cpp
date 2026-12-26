// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/frame_parity.h"

#include <algorithm>

namespace satellite::screen {

bool writeParityRows(const ShardPlan& plan, uint32_t block, uint32_t firstRow,
                     std::span<const uint8_t> frame, std::span<const std::span<uint8_t>> rows,
                     GfMultiplyAdd multiplyAdd) noexcept {
    if (!plan.valid() || block >= plan.blocks || frame.size() != plan.frameBytes) return false;
    const uint32_t available = plan.blockParityRows(block);
    if (firstRow > available || rows.size() > available - firstRow) return false;
    const auto fits = [&plan](std::span<uint8_t> row) { return row.size() == plan.shardBytes; };
    if (!std::all_of(rows.begin(), rows.end(), fits)) return false;

    for (const std::span<uint8_t> row : rows) std::fill(row.begin(), row.end(), uint8_t{0});
    // Data on the outside: each shard is read from memory once for all the rows.
    for (uint32_t position = 0; position < plan.blockDataShards(block); position++) {
        const uint32_t shard = plan.dataShardAt(block, position);
        const std::span<const uint8_t> data =
            frame.subspan(plan.offsetOf(shard), plan.bytesOf(shard));
        for (size_t i = 0; i < rows.size(); i++) {
            const uint32_t row = firstRow + static_cast<uint32_t>(i);
            multiplyAdd(rows[i].data(), data.data(), data.size(), parityCoefficient(row, position));
        }
    }
    return true;
}

} // namespace satellite::screen
