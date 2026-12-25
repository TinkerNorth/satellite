// SPDX-License-Identifier: LGPL-3.0-or-later
// Which frame is due, on a fake clock: a viewer that is behind, a picture that stopped
// changing, and reports that stopped. A case for each sentence of the contract.
#include "screen_test_support.h"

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

// Reports of a decoder that takes `decodeUs`, each one frame on, all but the last while
// it is behind.
struct Decoder {
    ViewerPace& pace;
    uint64_t nowUs = SECOND;
    uint32_t frame = 1;

    void behindFor(int pictures, uint64_t decodeUs) {
        pace.onReport(frame, true, nowUs);
        for (int i = 0; i < pictures; i++) {
            nowUs += decodeUs;
            pace.onReport(++frame, i + 1 < pictures, nowUs);
        }
    }
    // Every wait passes until the stream's own interval is reached.
    void inTimeUntil(uint64_t untilUs) {
        for (; nowUs < untilUs; nowUs += 50 * MS) pace.onReport(++frame, false, nowUs);
        nowUs = untilUs;
        pace.onReport(++frame, false, nowUs);
    }
};

void testLearning() {
    TEST("behind: the newest report decides, on and off");
    ViewerPace pace(INTERVAL_US);
    EXPECT(!pace.behind());
    pace.onReport(1, true, 0);
    EXPECT(pace.behind());
    pace.onReport(2, false, 10 * MS);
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

    TEST("behind: the time is read between two reports that both moved ackFrame");
    ViewerPace moved(INTERVAL_US);
    moved.onReport(5, true, 0);
    moved.onReport(5, true, 10 * MS); // the 100 ms report, or a gap's
    moved.onReport(5, true, 25 * MS);
    moved.onReport(6, true, 30 * MS);
    moved.onReport(6, false, 35 * MS);
    EXPECT_EQ(moved.intervalUs(), 33'000U);

    TEST("behind: only when the earlier of the two said so");
    ViewerPace idle(INTERVAL_US);
    idle.onReport(5, false, 0);
    idle.onReport(6, true, 500 * MS); // it waited for the frame, not for the decoder
    idle.onReport(6, false, 510 * MS);
    EXPECT_EQ(idle.intervalUs(), INTERVAL_US);

    TEST("behind: one raised with no picture leaving starts no measurement");
    ViewerPace four(INTERVAL_US);
    four.onReport(5, false, 0);
    four.onReport(5, true, 80 * MS); // four wait
    four.onReport(6, true, 200 * MS);
    EXPECT_EQ(four.intervalUs(), INTERVAL_US);
    four.onReport(7, false, 230 * MS);
    EXPECT_EQ(four.intervalUs(), 33'000U);

    TEST("behind: nothing learned, nothing changed");
    ViewerPace nothing(INTERVAL_US);
    nothing.onReport(5, true, 0);
    nothing.onReport(5, false, 50 * MS);
    EXPECT_EQ(nothing.intervalUs(), INTERVAL_US);
    EXPECT(!nothing.notBeforeUs(60 * MS));
}

void testMean() {
    TEST("behind: the mean is of the last four times");
    ViewerPace pace(INTERVAL_US);
    uint64_t now = 0;
    uint32_t frame = 1;
    pace.onReport(frame, true, now);
    for (const uint64_t took : {500, 500, 20, 30, 40, 50}) {
        now += took * MS;
        pace.onReport(++frame, true, now);
    }
    pace.onReport(frame, false, now + MS);
    EXPECT_EQ(pace.intervalUs(), 38'500U);

    TEST("behind: a time is forgotten after two seconds");
    ViewerPace old(INTERVAL_US);
    old.onReport(1, true, 0);
    old.onReport(2, true, 100 * MS);
    old.onReport(2, true, 2050 * MS);
    old.onReport(3, true, 2060 * MS); // took 1,960 ms
    old.onReport(3, true, 2090 * MS);
    old.onReport(3, false, 2101 * MS);       // the first is over two seconds old now
    EXPECT_EQ(old.intervalUs(), 1'000'000U); // and nothing is ever slower than a second
    ViewerPace both(INTERVAL_US);
    both.onReport(1, true, 0);
    both.onReport(2, true, 100 * MS);
    both.onReport(3, true, 140 * MS);
    both.onReport(3, false, 2120 * MS);
    EXPECT_EQ(both.intervalUs(), 44'000U);
}

void testSteps() {
    TEST("behind: a tenth closer after each wait, until the stream's interval");
    ViewerPace pace(INTERVAL_US);
    Decoder d{pace};
    d.behindFor(3, 25 * MS);
    const uint64_t start = d.nowUs;
    d.inTimeUntil(start + 1999 * MS);
    EXPECT_EQ(pace.intervalUs(), 27'500U);
    d.inTimeUntil(start + 2 * SECOND);
    EXPECT_EQ(pace.intervalUs(), 24'750U);
    d.inTimeUntil(start + 4 * SECOND);
    EXPECT_EQ(pace.intervalUs(), 22'275U);
    d.inTimeUntil(start + 6 * SECOND);
    EXPECT_EQ(pace.intervalUs(), 20'047U);
    d.inTimeUntil(start + 8 * SECOND);
    EXPECT_EQ(pace.intervalUs(), 18'042U);
    d.inTimeUntil(start + 10 * SECOND);
    EXPECT_EQ(pace.intervalUs(), INTERVAL_US);
    EXPECT(!pace.notBeforeUs(start + 10 * SECOND));

    TEST("behind: a step is due though no report comes to ask");
    ViewerPace alone(INTERVAL_US);
    Decoder a{alone};
    a.behindFor(3, 25 * MS);
    alone.onFrameSent(a.nowUs, a.nowUs);
    EXPECT(alone.notBeforeUs(a.nowUs + 2 * SECOND) == a.nowUs + 24'750);

    TEST("behind: again before that undoes the step, and the wait doubles to 32 s");
    ViewerPace back(INTERVAL_US);
    Decoder b{back};
    b.behindFor(3, 25 * MS);
    uint64_t wait = 2 * SECOND;
    for (int round = 0; round < 6; round++) {
        const uint64_t from = b.nowUs;
        b.inTimeUntil(from + wait - MS);
        EXPECT_EQ(back.intervalUs(), 27'500U);
        b.inTimeUntil(from + wait);
        EXPECT_EQ(back.intervalUs(), 24'750U);
        // Four wait and no picture leaves: these reports teach nothing.
        back.onReport(b.frame, true, b.nowUs);
        back.onReport(b.frame, false, b.nowUs);
        EXPECT_EQ(back.intervalUs(), 27'500U);
        wait = std::min(wait * 2, 32 * SECOND);
    }

    TEST("behind: what the new reports say takes the undone step's place");
    b.behindFor(3, 40 * MS);
    EXPECT_EQ(back.intervalUs(), 44'000U);

    TEST("behind: the wait is two seconds again once the stream's interval was reached");
    b.inTimeUntil(b.nowUs + 400 * SECOND);
    EXPECT_EQ(back.intervalUs(), INTERVAL_US);
    b.behindFor(3, 25 * MS);
    b.inTimeUntil(b.nowUs + 2 * SECOND);
    EXPECT_EQ(back.intervalUs(), 24'750U);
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
    pace.onFrameSent(3 * SECOND, 5 * SECOND);
    EXPECT(need(pace.notBeforeUs(d.nowUs)) >= 5 * SECOND + 27'500 - INTERVAL_US);
}

void testStill() {
    constexpr uint64_t STOPPED_US = 24'999; // an interval and a half
    TEST("still: a picture that stopped is sent again until its frame left the decoder");
    StillPicture still(INTERVAL_US);
    EXPECT(!still.repeatDueUs(0));
    still.onFrameSent(7, true, false, SECOND);
    EXPECT(still.repeatDueUs(6) == SECOND + STOPPED_US);
    EXPECT(!still.repeatDueUs(7));
    still.onFrameSent(8, false, false, SECOND + STOPPED_US);
    EXPECT(still.repeatDueUs(6) == SECOND + STOPPED_US + INTERVAL_US);
    EXPECT(!still.repeatDueUs(7)); // the frame that showed the change, or a later one
    EXPECT(!still.repeatDueUs(8));

    TEST("still: sixteen times at most, and the next change starts the count again");
    for (uint32_t frame = 9; frame < 24; frame++) {
        EXPECT(still.repeatDueUs(0).has_value());
        still.onFrameSent(frame, false, false, 2 * SECOND);
    }
    EXPECT(!still.repeatDueUs(0));
    still.onFrameSent(24, true, false, 3 * SECOND);
    for (uint32_t frame = 25; frame < 41; frame++) {
        EXPECT(still.repeatDueUs(0).has_value());
        still.onFrameSent(frame, false, false, 3 * SECOND);
    }
    EXPECT(!still.repeatDueUs(0));

    TEST("still: a keyframe of the same picture is for a decoder that has none of it");
    StillPicture anew(INTERVAL_US);
    anew.onFrameSent(1, true, true, 0);
    EXPECT(!anew.repeatDueUs(1));
    anew.onFrameSent(2, false, true, SECOND);
    EXPECT(anew.repeatDueUs(1).has_value());
    EXPECT(!anew.repeatDueUs(2));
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
        testLearning();
        testMean();
        testSteps();
        testOrders();
        testStill();
        testReports();
        testSentInTheLastSecond();
    });
}
