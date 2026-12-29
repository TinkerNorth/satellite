// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/cursor_shape_ring.h"
#include "core/screen/display_rect_mailbox.h"
#include "test_util.h"

#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

using namespace satellite::screen;

static void test_seqlock_publish_and_negative_origin_projection() {
    TEST("LockFreeDisplayRectTable: SAT-P0-5 negative-origin multi-monitor projection & seqlock");
    DisplayTopologySnapshot snap;
    // Monitor B (left of primary): [-1920, 0] 1920x1080
    // Monitor A (primary):         [0, 0]     2560x1440
    // Virtual desktop bounds:      [-1920, 0] 4480x1440
    snap.count = 2U;
    snap.entries[0] = DisplayRectEntry{displayKeyFromId("disp:primary"), 0, 0, 2560, 1440, true};
    snap.entries[1] = DisplayRectEntry{displayKeyFromId("disp:left"), -1920, 0, 1920, 1080, false};
    snap.recomputeVirtualDesktopBounds();
    EXPECT_EQ(snap.vdeskLeft, -1920);
    EXPECT_EQ(snap.vdeskTop, 0);
    EXPECT_EQ(snap.vdeskWidth, 4480);
    EXPECT_EQ(snap.vdeskHeight, 1440);

    LockFreeDisplayRectTable table;
    table.publish(snap);

    DisplayTopologySnapshot readBack;
    EXPECT(table.read(readBack));
    EXPECT_EQ(readBack.count, 2U);
    EXPECT_EQ(readBack.vdeskWidth, 4480);

    const uint32_t keyLeft = readBack.entries[1].displayKey;
    const uint32_t keyPrim = readBack.entries[0].displayKey;
    static_assert(displayKeyFromId("disp:left") != 0U);
    static_assert(displayKeyFromId("disp:primary") != 0U);
    static_assert(displayKeyFromId("disp:left") != displayKeyFromId("disp:primary"));
    EXPECT(keyLeft != 0U);
    EXPECT(keyPrim != 0U);
    EXPECT(keyLeft != keyPrim);

    // Top-left of left monitor maps to virtual desktop (0, 0).
    const VirtualDeskNorm leftOrigin = projectNormToVirtualDesk(readBack, keyLeft, 0U, 0U);
    EXPECT_EQ(leftOrigin.x, 0U);
    EXPECT_EQ(leftOrigin.y, 0U);

    // Bottom-right of primary monitor maps to virtual desktop (65535, 65535).
    const VirtualDeskNorm primCorner = projectNormToVirtualDesk(readBack, keyPrim, 65535U, 65535U);
    EXPECT_EQ(primCorner.x, 65535U);
    EXPECT_EQ(primCorner.y, 65535U);

    // Top-left of primary monitor (x = 0 -> relX = 1920 of 4479) lands near 28095/65535 (NOT 0!).
    const VirtualDeskNorm primOrigin = projectNormToVirtualDesk(readBack, keyPrim, 0U, 0U);
    EXPECT(primOrigin.x > 27000U && primOrigin.x < 29000U);
    EXPECT_EQ(primOrigin.y, 0U);

    // Unknown displayKey falls back cleanly to primary monitor.
    const VirtualDeskNorm fallback = projectNormToVirtualDesk(readBack, 0xDEADBEEFU, 0U, 0U);
    EXPECT_EQ(fallback.x, primOrigin.x);
    EXPECT_EQ(fallback.y, 0U);
}

static void test_cursor_shape_ring_multireader_zero_race_and_integrity() {
    TEST("B-9: CursorShapeRing lock-free 4-reader + 1-writer stress (zero torn reads, zero UAF)");
    auto ring = std::make_unique<CursorShapeRing>();
    auto copy = std::make_unique<CursorShapeCopy>();

    // Empty and oversized payloads are cleanly rejected without mutating state.
    EXPECT(!ring->publish(1U, 32U, 32U, 128U, {}));
    std::vector<uint8_t> oversized(MAX_CURSOR_SHAPE_BYTES + 1U, 0xAAU);
    EXPECT(!ring->publish(1U, 256U, 257U, 1024U, oversized));
    EXPECT_EQ(ring->latestGeneration(), 0ULL);

    uint64_t checkGen = 0ULL;
    EXPECT(!ring->copyIfNewer(checkGen, *copy));

    constexpr size_t READER_COUNT = 4U;
    constexpr uint64_t TOTAL_WRITES = 4000ULL;
    std::atomic<bool> writerDone{false};
    std::atomic<uint64_t> totalCopies{0ULL};
    std::atomic<uint64_t> corruptCount{0ULL};

    std::vector<std::thread> readers;
    readers.reserve(READER_COUNT);
    for (size_t r = 0U; r < READER_COUNT; ++r) {
        readers.emplace_back([&]() {
            auto local = std::make_unique<CursorShapeCopy>();
            uint64_t lastGen = 0ULL;
            while (!writerDone.load(std::memory_order_acquire) ||
                   lastGen < ring->latestGeneration()) {
                if (ring->copyIfNewer(lastGen, *local)) {
                    const uint64_t g = local->generation;
                    const auto expectedDim = static_cast<uint32_t>(32U + (g % 64U));
                    const uint32_t expectedBytes = expectedDim * 4U;
                    const auto expectedFill = static_cast<uint8_t>(g & 0xFFU);
                    bool bad =
                        (g != lastGen) || (local->kind != static_cast<uint8_t>(1U + (g % 3U))) ||
                        (local->width != expectedDim) || (local->height != expectedDim) ||
                        (local->pitch != expectedBytes) || (local->byteSize != expectedBytes);
                    if (!bad) {
                        for (uint32_t i = 0U; i < local->byteSize; ++i) {
                            if (local->bytes[i] != expectedFill) {
                                bad = true;
                                break;
                            }
                        }
                    }
                    if (bad) { corruptCount.fetch_add(1ULL, std::memory_order_relaxed); }
                    totalCopies.fetch_add(1ULL, std::memory_order_relaxed);
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }

    std::array<uint8_t, 1024> writeBuf{};
    for (uint64_t g = 1ULL; g <= TOTAL_WRITES; ++g) {
        const auto dim = static_cast<uint32_t>(32U + (g % 64U));
        const uint32_t byteLen = dim * 4U;
        const auto fill = static_cast<uint8_t>(g & 0xFFU);
        std::fill_n(writeBuf.data(), byteLen, fill);
        EXPECT(ring->publish(static_cast<uint8_t>(1U + (g % 3U)), dim, dim, byteLen,
                             std::span<const uint8_t>(writeBuf.data(), byteLen)));
    }
    writerDone.store(true, std::memory_order_release);
    for (std::thread& t : readers) { t.join(); }

    EXPECT_EQ(ring->latestGeneration(), TOTAL_WRITES);
    EXPECT_EQ(corruptCount.load(), 0ULL);
    EXPECT(totalCopies.load() >= READER_COUNT);

    ring->reset();
    EXPECT_EQ(ring->latestGeneration(), 0ULL);
}

int main() {
    return satellite::test::runMain("test_display_rect_mailbox", []() {
        test_seqlock_publish_and_negative_origin_projection();
        test_cursor_shape_ring_multireader_zero_race_and_integrity();
    });
}
