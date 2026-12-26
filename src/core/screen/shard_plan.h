// SPDX-License-Identifier: LGPL-3.0-or-later

// How a frame is cut into shards and blocks (docs/contract.md, "Frames, shards
// and parity"). Both ends compute the same plan from frameBytes and dataShards.
#pragma once

#include <cstdint>

namespace satellite::screen {

inline constexpr uint32_t MAX_DATA_SHARDS = 4096;
inline constexpr uint32_t BLOCK_MAX_DATA_SHARDS = 128;
inline constexpr uint32_t MAX_BLOCKS = MAX_DATA_SHARDS / BLOCK_MAX_DATA_SHARDS;
// A row's coefficients are inverses of (255 - row) XOR position, so a block of k
// data shards has rows 0 to 255 - k.
inline constexpr uint32_t PARITY_ROW_SPACE = 256;

inline constexpr uint32_t SHARD_LIMIT_START = 1140;
inline constexpr uint32_t SHARD_LIMIT_PROBED = 1412;
inline constexpr uint32_t MAX_FRAME_BYTES = MAX_DATA_SHARDS * SHARD_LIMIT_START;

constexpr uint32_t ceilDiv(uint32_t a, uint32_t b) noexcept { return a / b + (a % b != 0 ? 1 : 0); }

struct ShardPlan {
    uint32_t frameBytes = 0;
    uint32_t dataShards = 0;
    uint32_t shardBytes = 0;
    uint32_t blocks = 0;

    constexpr bool valid() const noexcept { return blocks != 0; }

    constexpr uint32_t blockDataShards(uint32_t block) const noexcept {
        return dataShards / blocks + (block < dataShards % blocks ? 1 : 0);
    }
    // Parity rows a block has in all, over the frame's whole life.
    constexpr uint32_t blockParityRows(uint32_t block) const noexcept {
        return PARITY_ROW_SPACE - blockDataShards(block);
    }
    constexpr uint32_t offsetOf(uint32_t dataShard) const noexcept {
        return dataShard * shardBytes;
    }
    // Only the last data shard may be short; parity shards never are.
    constexpr uint32_t bytesOf(uint32_t shard) const noexcept {
        return shard + 1 == dataShards ? frameBytes - offsetOf(shard) : shardBytes;
    }
    constexpr uint32_t blockOf(uint32_t shard) const noexcept {
        return (shard < dataShards ? shard : shard - dataShards) % blocks;
    }
    constexpr uint32_t positionOf(uint32_t dataShard) const noexcept { return dataShard / blocks; }
    constexpr uint32_t rowOf(uint32_t parityShard) const noexcept {
        return (parityShard - dataShards) / blocks;
    }
    // How many of a block's rows a flight of `parityShards` carries: rows 0 up.
    constexpr uint32_t flightRows(uint32_t parityShards, uint32_t block) const noexcept {
        return parityShards / blocks + (block < parityShards % blocks ? 1 : 0);
    }
    constexpr uint32_t dataShardAt(uint32_t block, uint32_t position) const noexcept {
        return position * blocks + block;
    }
    constexpr uint32_t parityShardAt(uint32_t block, uint32_t row) const noexcept {
        return dataShards + row * blocks + block;
    }
};

// The plan both fields of a VIDEO header describe, or an invalid one when no
// sender could have written the pair.
constexpr ShardPlan planFromHeader(uint32_t frameBytes, uint32_t dataShards) noexcept {
    if (frameBytes == 0 || frameBytes > MAX_FRAME_BYTES) return {};
    if (dataShards == 0 || dataShards > MAX_DATA_SHARDS) return {};
    const uint32_t shardBytes = ceilDiv(frameBytes, dataShards);
    if (shardBytes > SHARD_LIMIT_PROBED) return {};
    if ((dataShards - 1) * shardBytes >= frameBytes) return {};
    return {frameBytes, dataShards, shardBytes, ceilDiv(dataShards, BLOCK_MAX_DATA_SHARDS)};
}

constexpr ShardPlan planFrame(uint32_t frameBytes, uint32_t shardLimit) noexcept {
    if (shardLimit == 0 || shardLimit > SHARD_LIMIT_PROBED) return {};
    return planFromHeader(frameBytes, ceilDiv(frameBytes, shardLimit));
}

} // namespace satellite::screen
