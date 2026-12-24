// SPDX-License-Identifier: LGPL-3.0-or-later
// The shard plan, the field, every form of the kernel this CPU runs, and the
// parity rows, against the shared vectors.
#include "screen_test_support.h"

#include "adapters/screen/gf_kernel.h"
#include "core/hex.h"
#include "fixtures/screen-vectors/screen_vectors.h"
#include "test_util.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <set>
#include <string>

using namespace satellite::screen;
using namespace satellite::screen::test;

namespace {

std::string sha256(const Bytes& bytes) {
    std::array<uint8_t, crypto_hash_sha256_BYTES> hash{};
    crypto_hash_sha256(hash.data(), bytes.data(), bytes.size());
    return hexEncode(hash.data(), hash.size());
}

std::vector<Bytes> parityRows(const ShardPlan& plan, uint32_t block, uint32_t first, size_t count,
                              const Bytes& frame, GfMultiplyAdd kernel) {
    std::vector<Bytes> rows(count, Bytes(plan.shardBytes, 0xCC));
    std::vector<std::span<uint8_t>> spans(rows.begin(), rows.end());
    EXPECT(writeParityRows(plan, block, first, frame, spans, kernel));
    return rows;
}

void testPlans() {
    TEST("every plan vector: K, s, B and each block's size");
    for (const screen_vectors::Plan& v : screen_vectors::kPlans) {
        const ShardPlan plan = planFrame(v.frameBytes, v.shardLimit);
        EXPECT_EQ(plan.dataShards, v.dataShards);
        EXPECT_EQ(plan.shardBytes, v.shardSize);
        EXPECT_EQ(plan.blocks, v.blocks);
        EXPECT_EQ(v.blockData.size(), size_t{plan.blocks});
        for (uint32_t b = 0; b < plan.blocks; b++) {
            EXPECT_EQ(plan.blockDataShards(b), uint32_t{v.blockData[b]});
        }
        const ShardPlan read = planFromHeader(v.frameBytes, v.dataShards);
        EXPECT_EQ(read.shardBytes, plan.shardBytes);
        EXPECT_EQ(read.blocks, plan.blocks);
    }

    TEST("the two mappings invert each other and the shards cover the frame");
    for (const uint32_t bytes : {1U, 40000U, 145921U, 300000U, MAX_FRAME_BYTES}) {
        const ShardPlan plan = planFrame(bytes, SHARD_LIMIT_START);
        uint32_t covered = 0;
        for (uint32_t i = 0; i < plan.dataShards; i++) {
            EXPECT_EQ(plan.dataShardAt(plan.blockOf(i), plan.positionOf(i)), i);
            EXPECT(plan.positionOf(i) < plan.blockDataShards(plan.blockOf(i)));
            EXPECT_EQ(plan.offsetOf(i), covered);
            covered += plan.bytesOf(i);
        }
        EXPECT_EQ(covered, bytes);
        for (uint32_t i = plan.dataShards; i < plan.dataShards + 70; i++) {
            EXPECT_EQ(plan.parityShardAt(plan.blockOf(i), plan.rowOf(i)), i);
            EXPECT_EQ(plan.bytesOf(i), plan.shardBytes);
        }
    }

    TEST("frames past the limits have no plan");
    EXPECT(!planFrame(0, SHARD_LIMIT_START).valid());
    EXPECT(planFrame(MAX_FRAME_BYTES, SHARD_LIMIT_START).valid());
    EXPECT(!planFrame(MAX_FRAME_BYTES + 1, SHARD_LIMIT_START).valid());
    EXPECT(!planFrame(MAX_FRAME_BYTES + 1, SHARD_LIMIT_PROBED).valid());
    EXPECT(!planFrame(100, SHARD_LIMIT_PROBED + 1).valid());
    EXPECT(!planFrame(100, 0).valid());
}

void testField() {
    TEST("the field: carry-less multiplication modulo 0x11D, and every inverse");
    const auto slow = [](unsigned a, unsigned b) {
        unsigned product = 0;
        for (; b != 0; b >>= 1U) {
            if ((b & 1U) != 0) product ^= a;
            a <<= 1U;
            if (a > 0xFF) a ^= 0x11DU;
        }
        return product;
    };
    bool same = true;
    for (unsigned a = 0; a < 256; a++) {
        for (unsigned b = 0; b < 256; b++) {
            const auto x = static_cast<uint8_t>(a);
            const auto y = static_cast<uint8_t>(b);
            same = same && gfMultiply(x, y) == slow(a, b);
        }
        if (a != 0) {
            const auto x = static_cast<uint8_t>(a);
            EXPECT_EQ(int{gfMultiply(x, gfInverse(x))}, 1);
        }
    }
    EXPECT(same);
}

void testKernels() {
    TEST("every kernel equals the field for each coefficient, length and tail");
    const std::span<const GfKernel> kernels = availableGfKernels();
    EXPECT_EQ(std::string(kernels.front().name), std::string("scalar"));
#if defined(__aarch64__) || defined(_M_ARM64)
    EXPECT_EQ(std::string(fastestGfKernel().name), std::string("neon"));
#endif
    // Lengths past two of the widest step, at an odd offset, with guard bytes.
    constexpr size_t LONGEST = 100;
    constexpr size_t OFFSET = 3;
    const Bytes in = pattern(LONGEST + OFFSET, 11);
    const Bytes base = pattern(LONGEST + OFFSET + 1, 200);
    for (const GfKernel& kernel : kernels) {
        std::printf("  kernel: %s\n", kernel.name);
        bool same = true;
        for (unsigned c = 0; c < 256; c++) {
            for (size_t n = 0; n <= LONGEST; n++) {
                Bytes out = base;
                kernel.multiplyAdd(out.data() + OFFSET, in.data() + OFFSET, n,
                                   static_cast<uint8_t>(c));
                Bytes expected = base;
                for (size_t i = OFFSET; i < OFFSET + n; i++) {
                    expected[i] ^= gfMultiply(in[i], static_cast<uint8_t>(c));
                }
                same = same && out == expected;
            }
        }
        EXPECT(same);
        // Every input byte under every coefficient, in full steps.
        Bytes all(256);
        for (size_t i = 0; i < all.size(); i++) all[i] = static_cast<uint8_t>(i);
        same = true;
        for (unsigned c = 0; c < 256; c++) {
            Bytes out(all.size(), 0);
            kernel.multiplyAdd(out.data(), all.data(), all.size(), static_cast<uint8_t>(c));
            for (size_t i = 0; i < all.size(); i++) {
                same = same && out[i] == gfMultiply(all[i], static_cast<uint8_t>(c));
            }
        }
        EXPECT(same);
    }
}

void testParityVectors() {
    TEST("every parity vector, with every kernel");
    for (const screen_vectors::Parity& v : screen_vectors::kParity) {
        Bytes frame;
        for (const char* shard : v.data) {
            const Bytes bytes = fromHex(shard);
            frame.insert(frame.end(), bytes.begin(), bytes.end());
        }
        // Built by hand: one vector's last shard is shorter than a real cut makes it.
        const ShardPlan plan{static_cast<uint32_t>(frame.size()), v.blockDataShards, v.shardSize,
                             1};
        for (const GfKernel& kernel : availableGfKernels()) {
            for (const screen_vectors::ParityRow& row : v.rows) {
                const auto rows = parityRows(plan, 0, row.row, 1, frame, kernel.multiplyAdd);
                EXPECT(rows[0] == fromHex(row.parity));
            }
        }
    }
}

void testRebuildVectors() {
    TEST("every rebuild vector");
    for (const screen_vectors::Rebuild& v : screen_vectors::kRebuilds) {
        std::map<uint32_t, Bytes> data;
        for (uint32_t p = 0; p < v.blockDataShards; p++) data[p] = pattern(v.shardSize, v.seed + p);
        for (const uint16_t lost : v.lostPositions) data.erase(lost);
        std::map<uint32_t, Bytes> parity;
        for (const screen_vectors::ParityRow& row : v.parity) parity[row.row] = fromHex(row.parity);
        const auto rebuilt = rebuildBlock(v.blockDataShards, v.shardSize, data, parity);
        EXPECT(rebuilt.has_value());
        Bytes joined;
        for (const Bytes& shard : *rebuilt) joined.insert(joined.end(), shard.begin(), shard.end());
        EXPECT_EQ(sha256(joined), std::string(v.dataSha256));
    }
}

void testFlightRepairLoss() {
    TEST("any k shards rebuild a block: first flight, then fresh rows for what is missing");
    satellite::test::SplitMix64 random{0xFEC};
    const GfMultiplyAdd kernel = fastestGfKernel().multiplyAdd;
    const Bytes frame = pattern(300000, 21);
    const ShardPlan plan = planFrame(300000, SHARD_LIMIT_START);
    for (uint32_t block = 0; block < plan.blocks; block++) {
        const uint32_t k = plan.blockDataShards(block);
        std::map<uint32_t, Bytes> data;
        for (uint32_t p = 0; p < k; p++) {
            const uint32_t shard = plan.dataShardAt(block, p);
            Bytes bytes(frame.begin() + plan.offsetOf(shard),
                        frame.begin() + plan.offsetOf(shard) + plan.bytesOf(shard));
            bytes.resize(plan.shardBytes, 0);
            data[p] = bytes;
        }
        const std::map<uint32_t, Bytes> all = data;
        while (data.size() > k - 9) data.erase(static_cast<uint32_t>(random() % k));
        std::map<uint32_t, Bytes> parity;
        const auto flight = parityRows(plan, block, 0, 4, frame, kernel);
        for (uint32_t r = 0; r < 4; r++) parity[r] = flight[r];
        EXPECT(!rebuildBlock(k, plan.shardBytes, data, parity));
        const auto repair = parityRows(plan, block, 4, 5, frame, kernel);
        for (uint32_t r = 0; r < 5; r++) parity[4 + r] = repair[r];
        const auto rebuilt = rebuildBlock(k, plan.shardBytes, data, parity);
        EXPECT(rebuilt.has_value());
        bool same = true;
        for (const auto& [p, bytes] : all) same = same && (*rebuilt)[p] == bytes;
        EXPECT(same);
    }

    TEST("rows, blocks and outputs that do not fit the plan write nothing");
    Bytes out(plan.shardBytes, 0xCC);
    const std::array<std::span<uint8_t>, 1> one{std::span(out)};
    const uint32_t rows = plan.blockParityRows(0);
    EXPECT(writeParityRows(plan, 0, rows - 1, frame, one, kernel));
    std::fill(out.begin(), out.end(), uint8_t{0xCC});
    EXPECT(!writeParityRows(plan, 0, rows, frame, one, kernel));
    EXPECT(!writeParityRows(plan, plan.blocks, 0, frame, one, kernel));
    EXPECT(!writeParityRows(plan, 0, 0, std::span(frame).first(10), one, kernel));
    const std::array<std::span<uint8_t>, 1> small{std::span(out).first(10)};
    EXPECT(!writeParityRows(plan, 0, 0, frame, small, kernel));
    EXPECT(out == Bytes(plan.shardBytes, 0xCC));
}

} // namespace

int main() {
    return satellite::test::runMain("test_frame_parity", [] {
        if (sodium_init() < 0) return 1;
        testPlans();
        testField();
        testKernels();
        testParityVectors();
        testRebuildVectors();
        testFlightRepairLoss();
        return 0;
    });
}
