// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/display_rect_mailbox.h"
#include "test_util.h"

#include <cmath>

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

int main() {
    return satellite::test::runMain("test_display_rect_mailbox", []() {
        test_seqlock_publish_and_negative_origin_projection();
    });
}
