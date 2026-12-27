// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/vdisplay_wire.h"
#include "test_util.h"

#include <cstring>
#include <vector>

using namespace satellite::screen;

namespace {

void testControlBlockAndMailboxes() {
    TEST("VDisplayControlBlock init, validation, and seqlock order/status round-trips");
    VDisplayControlBlock block{};
    const uint32_t ver[4] = {1, 2, 3, 4};
    initControlBlock(block, ver, VDISPLAY_CAP_IN_DRIVER_ENCODE | VDISPLAY_CAP_HDR10);
    EXPECT(validateControlBlock(block));
    EXPECT_EQ(block.version.driverVersion[1], 2U);

    VDisplayOrderSnapshot order;
    order.orderId = 42;
    order.kind = 2;
    order.codec = 1;
    order.hdr10 = 1;
    order.cursorSeparate = 1;
    order.frame = 1001;
    order.refFrame = 1000;
    order.targetBytes = 48000;
    order.maxBytes = 96000;
    order.bitsPerSecond = 25'000'000ULL;
    order.encodeWidth = 2560;
    order.encodeHeight = 1440;
    order.encodeFps = 120;
    order.hostHeartbeatUs = 123456789ULL;
    writeOrderMailbox(block.order, order);

    VDisplayOrderSnapshot readOrder{};
    EXPECT(readOrderMailbox(block.order, readOrder));
    EXPECT(readOrder == order);

    // Odd seqNo simulates mid-write torn mailbox -> reader must reject cleanly.
    block.order.seqNo.store(3U, std::memory_order_release);
    EXPECT(!readOrderMailbox(block.order, readOrder, 2U));

    VDisplayStatusSnapshot status;
    status.state = VDISPLAY_STATE_STREAMING;
    status.activeWidth = 2560;
    status.activeHeight = 1440;
    status.activeRefreshHz = 240;
    status.activeColorSpace = 1;
    status.activeEncoder = 2;
    status.bypassActive = 1;
    status.realtimeGpuPrio = 1;
    status.lastCaptureWaitUs = 410;
    status.lastEncodeUs = 1820;
    status.lastErrorCode = -12;
    status.lastErrorStage = 1;
    status.driverHeartbeatUs = 987654321ULL;
    status.qpcFrequency = 10'000'000ULL;
    writeDriverStatus(block.status, status);

    VDisplayStatusSnapshot readStatus{};
    EXPECT(readDriverStatus(block.status, readStatus));
    EXPECT(readStatus == status);

    block.version.magic = 0;
    EXPECT(!validateControlBlock(block));
}

void testAuRingPushPopWrapOverflow() {
    TEST("VDisplayAuRing SPSC push/pop wrap-around and overflow drop counting");
    constexpr uint32_t SLOTS = 4U;
    constexpr uint32_t PAYLOAD_CAP = 256U;
    const size_t totalBytes = vdisplayAuRingBytes(SLOTS, PAYLOAD_CAP);
    alignas(64) std::vector<uint8_t> mem(totalBytes, 0);
    EXPECT(initAuRing(mem, SLOTS, PAYLOAD_CAP));
    EXPECT(validateAuRing(mem));

    // Push SLOTS items -> succeeds; (SLOTS + 1)th overflows and increments overflowDrops.
    for (uint32_t i = 0; i < SLOTS; ++i) {
        VDisplayAuSlotHeader hdr;
        hdr.orderId = i + 1U;
        hdr.frame = 100U + i;
        hdr.flags = VDISPLAY_AU_FLAG_CHANGED | (i == 0U ? VDISPLAY_AU_FLAG_KEYFRAME : 0U);
        hdr.captureWaitUs = 200U + i;
        hdr.encodeUs = 1500U + i;
        std::vector<uint8_t> payload(32U + i, static_cast<uint8_t>(0xA0U + i));
        EXPECT(pushAuRing(mem, hdr, payload));
    }
    VDisplayAuSlotHeader extra;
    extra.frame = 999U;
    const std::vector<uint8_t> extraPayload(16U, 0xFFU);
    EXPECT(!pushAuRing(mem, extra, extraPayload));

    const auto* ringHdr = reinterpret_cast<const VDisplayAuRingHeader*>(mem.data());
    EXPECT_EQ(ringHdr->overflowDrops.load(), uint64_t{1});

    // Pop all SLOTS and verify FIFO integrity, then wrap around for another 10 frames.
    std::vector<uint8_t> buf(PAYLOAD_CAP, 0);
    for (uint32_t i = 0; i < SLOTS; ++i) {
        VDisplayAuSlotHeader outHdr{};
        size_t outBytes = 0;
        EXPECT(popAuRing(mem, outHdr, buf, outBytes));
        EXPECT_EQ(outHdr.frame, 100U + i);
        EXPECT_EQ(outBytes, size_t{32U + i});
        EXPECT_EQ(buf[0], static_cast<uint8_t>(0xA0U + i));
    }
    VDisplayAuSlotHeader emptyHdr{};
    size_t emptyBytes = 0;
    EXPECT(!popAuRing(mem, emptyHdr, buf, emptyBytes));

    for (uint32_t i = 0; i < 10U; ++i) {
        VDisplayAuSlotHeader hdr;
        hdr.frame = 500U + i;
        const std::vector<uint8_t> payload(20U, static_cast<uint8_t>(i));
        EXPECT(pushAuRing(mem, hdr, payload));
        VDisplayAuSlotHeader outHdr{};
        size_t outBytes = 0;
        EXPECT(popAuRing(mem, outHdr, buf, outBytes));
        EXPECT_EQ(outHdr.frame, 500U + i);
        EXPECT_EQ(outBytes, size_t{20});
        EXPECT_EQ(buf[19], static_cast<uint8_t>(i));
    }
}

void testCursorSectionAndQpcMath() {
    TEST("VDisplayCursorSection seqlock round-trip and overflow-safe QPC delta conversion");
    std::vector<uint8_t> section(VDISPLAY_CURSOR_SECTION_BYTES, 0);
    VDisplayCursorSnapshot meta;
    meta.shapeGen = 7;
    meta.visible = true;
    meta.kind = 1;
    meta.hotspotX = 4;
    meta.hotspotY = 8;
    meta.x = 640;
    meta.y = 360;
    meta.width = 16;
    meta.height = 16;
    meta.pitch = 64;
    const std::vector<uint8_t> shape(size_t{16} * 16U * 4U, 0x5AU);
    EXPECT(writeCursorSection(section, meta, shape));

    VDisplayCursorSnapshot outMeta{};
    std::vector<uint8_t> outShape(shape.size(), 0);
    EXPECT(readCursorSection(section, outMeta, outShape));
    EXPECT_EQ(outMeta.shapeGen, 7U);
    EXPECT(outMeta.visible);
    EXPECT_EQ(outMeta.x, 640);
    EXPECT_EQ(outMeta.y, 360);
    EXPECT_EQ(outMeta.shapeBytes, static_cast<uint32_t>(shape.size()));
    EXPECT(outShape == shape);

    // Overflow-safe QPC conversion (10 MHz clock -> 10 ticks per microsecond)
    EXPECT_EQ(qpcDeltaToUs(20'000'000ULL, 10'000'000ULL, 10'000'000ULL), 1'000'000ULL);
    EXPECT_EQ(qpcDeltaToUs(100ULL, 200ULL, 10'000'000ULL), 0ULL);
    EXPECT_EQ(qpcDeltaToUs(1000ULL, 0ULL, 0ULL), 0ULL);
    // Large delta that would overflow naive (delta * 1'000'000) in uint64_t
    const uint64_t hugeFreq = 10'000'000ULL;
    const uint64_t hugeDelta = 100'000'000'000'000ULL; // 10^7 seconds
    EXPECT_EQ(qpcDeltaToUs(hugeDelta, 0ULL, hugeFreq), 10'000'000'000'000ULL);
}

} // namespace

int main() {
    return satellite::test::runMain("test_vdisplay_wire", [] {
        testControlBlockAndMailboxes();
        testAuRingPushPopWrapOverflow();
        testCursorSectionAndQpcMath();
    });
}
