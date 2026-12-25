// SPDX-License-Identifier: LGPL-3.0-or-later
// Which frame is due, on a fake clock: a viewer that is behind, a picture that stopped
// changing, and reports that stopped. A case for each sentence of the contract.
#include "screen_test_support.h"

#include "core/screen/media_wire.h"
#include "core/screen/report_watch.h"
#include "core/screen/sent_frames.h"
#include "core/screen/still_picture.h"
#include "core/screen/viewer_pace.h"
#include "test_util.h"

#include <algorithm>

using namespace satellite::screen;
using satellite::screen::test::need;

namespace {

constexpr uint64_t MS = 1'000;
constexpr uint64_t SECOND = 1'000 * MS;
constexpr uint32_t INTERVAL_US = 16'666;

// Reports of a decoder that takes `decodeUs`, all but the last while it is behind.
struct Decoder {
    ViewerPace& pace;
    uint64_t nowUs = SECOND;

    void behindFor(int pictures, uint64_t decodeUs) {
        pace.onReport(true, 0, nowUs);
        for (int i = 0; i < pictures; i++) {
            nowUs += decodeUs;
            pace.onReport(i + 1 < pictures, static_cast<uint16_t>(decodeUs / 10), nowUs);
        }
    }
    void inTimeUntil(uint64_t untilUs) {
        for (; nowUs < untilUs; nowUs += 50 * MS) pace.onReport(false, 0, nowUs);
        nowUs = untilUs;
        pace.onReport(false, 0, nowUs);
    }
};

void testDecodeTime() {
    TEST("behind: the newest report decides, on and off");
    ViewerPace pace(INTERVAL_US);
    EXPECT(!pace.behind());
    pace.onReport(true, 0, 0);
    EXPECT(pace.behind());
    pace.onReport(false, 0, 10 * MS);
    EXPECT(!pace.behind());

    TEST("behind: frames are ordered one decode and a tenth apart once it is off");
    ViewerPace slow(INTERVAL_US);
    Decoder d{slow};
    d.behindFor(3, 25 * MS);
    EXPECT_EQ(slow.intervalUs(), 27'500U);
    slow.onFrameSent(d.nowUs, d.nowUs);
    EXPECT(slow.notBeforeUs(d.nowUs) == d.nowUs + 27'500);

    TEST("behind: never closer than the stream's own interval");
    ViewerPace quick(INTERVAL_US);
    Decoder q{quick};
    q.behindFor(3, 10 * MS);
    EXPECT_EQ(quick.intervalUs(), INTERVAL_US);
    EXPECT(!quick.notBeforeUs(q.nowUs));

    TEST("behind: the newest time the viewer gave counts, and one that says nothing takes none "
         "away");
    ViewerPace newest(INTERVAL_US);
    newest.onReport(true, 4'000, 0);
    newest.onReport(true, 3'000, 40 * MS);
    newest.onReport(true, 0, 60 * MS);
    newest.onReport(false, 0, 80 * MS);
    EXPECT_EQ(newest.intervalUs(), 33'000U);
    ViewerPace last(INTERVAL_US);
    last.onReport(true, 4'000, 0);
    last.onReport(false, 3'000, 40 * MS); // the report that ends it counts too
    EXPECT_EQ(last.intervalUs(), 33'000U);

    TEST("behind: when reports come says nothing about the decoder");
    ViewerPace held(INTERVAL_US);
    held.onReport(true, 2'000, 0);
    held.onReport(true, 2'000, 900 * MS);
    held.onReport(false, 2'000, 1'800 * MS);
    EXPECT_EQ(held.intervalUs(), 22'000U);

    TEST("behind: a time from before it is not taken for this one");
    ViewerPace before(INTERVAL_US);
    before.onReport(true, 4'000, 0);
    before.onReport(false, 0, 40 * MS);
    before.onReport(false, 0, 40 * MS + SECOND);
    EXPECT_EQ(before.intervalUs(), INTERVAL_US);
    before.onReport(false, 9'000, 2 * SECOND);
    before.onReport(true, 0, 9 * SECOND);
    before.onReport(false, 0, 9 * SECOND + 50 * MS);
    EXPECT_EQ(before.intervalUs(), INTERVAL_US);

    TEST("behind: no time given, nothing changed");
    ViewerPace nothing(INTERVAL_US);
    nothing.onReport(true, 0, 0);
    nothing.onReport(false, 0, 50 * MS);
    EXPECT_EQ(nothing.intervalUs(), INTERVAL_US);
    EXPECT(!nothing.notBeforeUs(60 * MS));

    TEST("behind: the longest time a report can give");
    ViewerPace longest(INTERVAL_US);
    longest.onReport(true, REPORT_FIELD_SATURATED, 0);
    longest.onReport(false, REPORT_FIELD_SATURATED, 50 * MS);
    EXPECT_EQ(longest.intervalUs(), 720'885U);
}

void testTries() {
    TEST("slow for a moment: the stream's own interval is tried a second after BEHIND went off");
    ViewerPace pace(INTERVAL_US);
    Decoder d{pace};
    d.behindFor(3, 25 * MS);
    const uint64_t start = d.nowUs;
    d.inTimeUntil(start + SECOND - MS);
    EXPECT_EQ(pace.intervalUs(), 27'500U);
    d.inTimeUntil(start + SECOND);
    EXPECT_EQ(pace.intervalUs(), INTERVAL_US);
    EXPECT(!pace.notBeforeUs(start + SECOND));

    TEST("slow for a moment: the try is due though no report comes to ask");
    ViewerPace alone(INTERVAL_US);
    Decoder a{alone};
    a.behindFor(2, 600 * MS); // 660 ms from one order to the next
    const uint64_t off = a.nowUs;
    alone.onFrameSent(off + 500 * MS, off + 500 * MS);
    EXPECT(alone.notBeforeUs(off + 500 * MS) == off + SECOND);
    EXPECT(!alone.notBeforeUs(off + SECOND));

    TEST("slow for good: tried after 1, 2, 4, 8, 16, 32 and 32 seconds");
    ViewerPace slow(INTERVAL_US);
    Decoder b{slow};
    for (const uint64_t wait : {1, 2, 4, 8, 16, 32, 32}) {
        b.behindFor(3, 25 * MS);
        const uint64_t from = b.nowUs;
        b.inTimeUntil(from + wait * SECOND - MS);
        EXPECT_EQ(slow.intervalUs(), 27'500U);
        b.inTimeUntil(from + wait * SECOND);
        EXPECT_EQ(slow.intervalUs(), INTERVAL_US);
        b.inTimeUntil(b.nowUs + 5 * SECOND - MS); // and BEHIND returns just within 5 s
    }

    TEST("a try that was kept for 5 s: the next BEHIND is a new slow moment");
    b.behindFor(3, 25 * MS);
    b.inTimeUntil(b.nowUs + 32 * SECOND);
    b.inTimeUntil(b.nowUs + 6 * SECOND);
    b.behindFor(3, 25 * MS);
    const uint64_t anew = b.nowUs;
    b.inTimeUntil(anew + SECOND - MS);
    EXPECT_EQ(slow.intervalUs(), 27'500U);
    b.inTimeUntil(anew + SECOND);
    EXPECT_EQ(slow.intervalUs(), INTERVAL_US);

    TEST("BEHIND before the try: the wait starts again at the same length");
    ViewerPace again(INTERVAL_US);
    Decoder c{again};
    c.behindFor(3, 25 * MS);
    for (int round = 0; round < 4; round++) {
        c.inTimeUntil(c.nowUs + 900 * MS);
        c.behindFor(5, 40 * MS);
        EXPECT_EQ(again.intervalUs(), 44'000U); // what the new reports say
    }
    c.inTimeUntil(c.nowUs + SECOND - MS);
    EXPECT_EQ(again.intervalUs(), 44'000U);
    c.inTimeUntil(c.nowUs + MS);
    EXPECT_EQ(again.intervalUs(), INTERVAL_US);

    TEST("BEHIND after a try with nothing learned: the try goes on");
    c.inTimeUntil(c.nowUs + 3 * SECOND);
    again.onReport(true, 0, c.nowUs);
    again.onReport(false, 0, c.nowUs + 10 * MS);
    EXPECT_EQ(again.intervalUs(), INTERVAL_US);
    EXPECT(again.slowed());
    c.nowUs += 10 * MS;
    c.inTimeUntil(c.nowUs + 5 * SECOND);
    EXPECT(!again.slowed());
}

void testSlowed() {
    TEST("slowed: a stall that led to no spacing is none");
    ViewerPace pace(INTERVAL_US);
    pace.onReport(false, 0, 0);
    pace.onReport(true, 0, 20 * MS);
    EXPECT(!pace.slowed());
    pace.onReport(false, 0, 50 * MS);
    EXPECT(!pace.slowed());

    TEST("slowed: from the first spacing on, through a failed try, BEHIND or not");
    Decoder d{pace};
    d.behindFor(3, 25 * MS);
    EXPECT(pace.slowed());
    d.inTimeUntil(d.nowUs + SECOND);
    EXPECT_EQ(pace.intervalUs(), INTERVAL_US);
    EXPECT(pace.slowed());
    d.inTimeUntil(d.nowUs + 2 * SECOND);
    pace.onReport(true, 0, d.nowUs);
    EXPECT(pace.slowed());
    d.behindFor(3, 25 * MS);
    EXPECT(pace.slowed());

    TEST("slowed: until the stream's own interval was kept for 5 s");
    d.inTimeUntil(d.nowUs + 2 * SECOND);
    EXPECT_EQ(pace.intervalUs(), INTERVAL_US);
    const uint64_t tried = d.nowUs;
    d.inTimeUntil(tried + 5 * SECOND - MS);
    EXPECT(pace.slowed());
    d.inTimeUntil(tried + 5 * SECOND);
    EXPECT(!pace.slowed());
}

void testOrders() {
    TEST("pace: orders of a display that steps are an interval apart on average");
    ViewerPace pace(INTERVAL_US);
    Decoder d{pace};
    d.behindFor(3, 25 * MS);
    uint64_t ordered = uint64_t{60} * INTERVAL_US;
    const uint64_t first = ordered;
    uint64_t before = 0;
    int frames = 0;
    while (ordered < first + SECOND) {
        // The picture changes on the stream's own grid.
        const uint64_t captured = (ordered + INTERVAL_US - 1) / INTERVAL_US * INTERVAL_US;
        pace.onFrameSent(ordered, captured);
        frames++;
        before = ordered;
        ordered = need(pace.notBeforeUs(d.nowUs));
        EXPECT(ordered >= before + 27'500);
    }
    EXPECT(frames >= 35 && frames <= 37);

    TEST("pace: an order that stood while nothing changed does not let two through at once");
    pace.onFrameSent(d.nowUs, d.nowUs + 500 * MS);
    EXPECT(need(pace.notBeforeUs(d.nowUs)) >= d.nowUs + 500 * MS + 27'500 - INTERVAL_US);
}

void testStill() {
    constexpr uint64_t STOPPED_US = 24'999; // an interval and a half
    TEST("still: a picture that stopped is sent again until its frame left the decoder");
    StillPicture still(INTERVAL_US);
    EXPECT(!still.repeatDueUs(0));
    still.onFrameSent({7, 6}, true, SECOND);
    EXPECT(still.repeatDueUs(6) == SECOND + STOPPED_US);
    EXPECT(!still.repeatDueUs(7));
    still.onFrameSent({8, 7}, false, SECOND + STOPPED_US);
    EXPECT(still.repeatDueUs(6) == SECOND + STOPPED_US + INTERVAL_US);
    EXPECT(!still.repeatDueUs(7)); // the frame that showed the change, or a later one
    EXPECT(!still.repeatDueUs(8));

    TEST("still: sixteen times at most, and the next change starts the count again");
    for (uint32_t frame = 9; frame < 24; frame++) {
        EXPECT(still.repeatDueUs(0).has_value());
        still.onFrameSent({frame, frame - 1}, false, 2 * SECOND);
    }
    EXPECT(!still.repeatDueUs(0));
    still.onFrameSent({24, 23}, true, 3 * SECOND);
    for (uint32_t frame = 25; frame < 41; frame++) {
        EXPECT(still.repeatDueUs(0).has_value());
        still.onFrameSent({frame, frame - 1}, false, 3 * SECOND);
    }
    EXPECT(!still.repeatDueUs(0));

    TEST("still: a keyframe of the same picture is for a decoder that has none of it");
    StillPicture anew(INTERVAL_US);
    anew.onFrameSent({1, 0}, true, 0);
    EXPECT(!anew.repeatDueUs(1));
    anew.onFrameSent({2, 0}, false, SECOND);
    EXPECT(anew.repeatDueUs(1).has_value());
    EXPECT(!anew.repeatDueUs(2));

    TEST("still: the viewer's chain starting again starts the count again, change or none");
    const auto repeatAll = [](StillPicture& picture, uint32_t frame) {
        uint32_t repeats = 0;
        for (; picture.repeatDueUs(0); repeats++) {
            picture.onFrameSent({++frame, frame - 1}, false, SECOND);
        }
        return repeats;
    };
    StillPicture over(INTERVAL_US);
    over.onFrameSent({1, 0}, true, 0);
    EXPECT_EQ(repeatAll(over, 1), 16U);
    over.onFrameSent({18, 0}, false, SECOND);
    EXPECT_EQ(repeatAll(over, 18), 16U);
    over.onFrameSent({35, 30}, false, SECOND);
    EXPECT_EQ(repeatAll(over, 35), 16U);
}

void testReports() {
    TEST("no reports: frames stop 250 ms after the last one");
    ReportWatch watch;
    watch.start(SECOND, 0);
    EXPECT(!watch.stopped(SECOND + 250 * MS, std::nullopt));
    EXPECT(watch.stopped(SECOND + 250 * MS + 1, std::nullopt));

    TEST("no reports: until one is measured, the round trip is what the proof took");
    ReportWatch far;
    far.start(SECOND, 400'000);
    EXPECT(!far.stopped(SECOND + 650 * MS, std::nullopt));
    EXPECT(far.stopped(SECOND + 650 * MS + 1, std::nullopt));
    EXPECT(far.stopped(SECOND + 251 * MS, 500));

    TEST("no reports: and the measured round trip later");
    watch.onReport(2 * SECOND);
    EXPECT(!watch.stopped(2 * SECOND + 290 * MS, 40'000));
    EXPECT(watch.stopped(2 * SECOND + 290 * MS + 1, 40'000));
    EXPECT_EQ(watch.stopsUs(40'000), 2 * SECOND + 290 * MS);

    TEST("no reports: the next one starts them again");
    watch.onReport(9 * SECOND);
    EXPECT(!watch.stopped(9 * SECOND, 40'000));
}

void testSentInTheLastSecond() {
    TEST("frames sent: none yet, and then one for each, up to a second's");
    SentFrames sent;
    EXPECT_EQ(sent.inLastSecond(0), 0U);
    EXPECT_EQ(sent.inLastSecond(5 * SECOND), 0U);
    sent.onFrameSent(0);
    EXPECT_EQ(sent.inLastSecond(0), 1U);
    uint64_t nowUs = 0;
    for (uint32_t frame = 1; frame < 300; frame++) {
        nowUs += 10 * MS;
        sent.onFrameSent(nowUs);
        EXPECT_EQ(sent.inLastSecond(nowUs), std::min(frame + 1, 100U));
    }

    TEST("frames sent: the figure falls while the screen is still, with nobody to say so");
    EXPECT_EQ(sent.inLastSecond(nowUs + 500 * MS), 50U);
    EXPECT_EQ(sent.inLastSecond(nowUs + SECOND - 1), 1U);
    EXPECT_EQ(sent.inLastSecond(nowUs + SECOND), 0U);

    TEST("frames sent: a frame sent while the figure is read counts");
    sent.onFrameSent(nowUs + 2 * SECOND);
    EXPECT_EQ(sent.inLastSecond(nowUs + 2 * SECOND - 1), 1U);
}

} // namespace

int main() {
    return satellite::test::runMain("test_frame_pace", [] {
        testDecodeTime();
        testTries();
        testSlowed();
        testOrders();
        testStill();
        testReports();
        testSentInTheLastSecond();
    });
}
