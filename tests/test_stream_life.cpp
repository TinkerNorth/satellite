// SPDX-License-Identifier: LGPL-3.0-or-later
// A stream's life on a fake clock: who knocks, when it pauses, how it ends, and
// how its datagrams grow and shrink with the path.
#include "core/screen/stream_life.h"
#include "test_util.h"

#include <algorithm>
#include <vector>

using namespace satellite::screen;

namespace {

constexpr uint64_t MS = 1'000;
constexpr uint64_t SECOND = 1'000 * MS;
constexpr uint32_t INTERVAL_US = 16'666;

struct Happened {
    uint64_t atUs = 0;
    LifeEffect effect;
};

class Driver {
  public:
    // `lateUs`: how late the owner's thread may wake, a different amount each time.
    explicit Driver(bool picture = true, uint64_t lateUs = 0)
        : life(picture, INTERVAL_US), lateUs_(lateUs) {}

    // Sleeps as the owner will: until nextDueUs or a little past it, never on a grid.
    void runUntil(uint64_t untilUs) {
        while (const auto due = life.nextDueUs()) {
            const uint64_t wakesUs =
                std::max(*due, nowUs) + (lateUs_ == 0 ? 0 : random_() % lateUs_);
            if (wakesUs > untilUs) break;
            nowUs = wakesUs;
            const size_t before = log.size();
            const LifeState stateBefore = life.state();
            take(life.tick(nowUs));
            // Woken on time there is always something to do.
            EXPECT(lateUs_ != 0 || log.size() > before || life.state() != stateBefore);
            // A due time that is past when the turn is over spins the owner's thread.
            const auto next = life.nextDueUs();
            EXPECT(!next || *next > nowUs);
            if (next && *next <= nowUs) return;
        }
        nowUs = untilUs;
    }

    void hearEvery(uint64_t everyUs, uint64_t untilUs) {
        while (nowUs + everyUs <= untilUs) {
            runUntil(nowUs + everyUs);
            take(life.onDatagram(nowUs));
        }
    }

    void take(const LifeEffects& effects) {
        for (const LifeEffect& effect : effects) log.push_back({nowUs, effect});
    }

    std::vector<Happened> of(LifeEffectKind kind) const {
        std::vector<Happened> out;
        for (const Happened& h : log) {
            if (h.effect.kind == kind) out.push_back(h);
        }
        return out;
    }

    // The viewer is heard, and what it says proves its address.
    void open() {
        life.onDatagram(nowUs);
        take(life.onProven(nowUs));
    }

    StreamLife life;
    uint64_t nowUs = 0;
    std::vector<Happened> log;

  private:
    uint64_t lateUs_;
    satellite::test::SplitMix64 random_{0x1A7E};
};

void testOpening() {
    TEST("opening: a probe with no padding every 50 ms for 5 s, then it ends at 10 s without END");
    Driver d;
    d.runUntil(11 * SECOND);
    const auto probes = d.of(LifeEffectKind::SendProbe);
    EXPECT_EQ(probes.size(), size_t{100});
    for (size_t i = 0; i < probes.size(); i++) {
        EXPECT_EQ(probes[i].atUs, i * 50 * MS);
        EXPECT_EQ(int{probes[i].effect.datagramBytes}, 40);
    }
    EXPECT(d.of(LifeEffectKind::SendEnd).empty());
    const auto closed = d.of(LifeEffectKind::Closed);
    EXPECT_EQ(closed.size(), size_t{1});
    EXPECT_EQ(closed[0].atUs, 10 * SECOND);
    EXPECT(closed[0].effect.reason == EndReason::ViewerLost);
    EXPECT(d.life.state() == LifeState::Ended);
    EXPECT(d.of(LifeEffectKind::StartMedia).empty());

    TEST("opening: the owner's thread wakes late by any amount, and never spins");
    for (int i = 0; i < 200; i++) {
        Driver late(true, 1 + static_cast<uint64_t>(i) * 997);
        late.runUntil(12 * SECOND);
        EXPECT_EQ(late.of(LifeEffectKind::Closed).size(), size_t{1});
        Driver opened(true, 1 + static_cast<uint64_t>(i) * 997);
        opened.open();
        opened.runUntil(12 * SECOND);
        EXPECT(opened.life.state() != LifeState::Live);
    }

    TEST("opening: a datagram alone opens nothing: the knocking goes on until the address is "
         "proven");
    Driver o;
    o.runUntil(80 * MS);
    o.take(o.life.onDatagram(o.nowUs));
    EXPECT(o.life.state() == LifeState::Opening);
    EXPECT(o.of(LifeEffectKind::StartMedia).empty());
    o.runUntil(120 * MS);
    EXPECT_EQ(o.of(LifeEffectKind::SendProbe).back().atUs, 100 * MS);
    o.open();
    EXPECT(o.life.state() == LifeState::Live);
    EXPECT_EQ(o.of(LifeEffectKind::StartMedia).size(), size_t{1});
    o.hearEvery(SECOND, 4 * SECOND);
    for (const Happened& h : o.of(LifeEffectKind::SendProbe)) {
        EXPECT(h.atUs < 120 * MS || h.effect.datagramBytes == 1472);
    }
}

void testPathProbing() {
    TEST("path size: 1,472 a few times in the first second, and the limit follows the answer");
    Driver d;
    d.open();
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    d.hearEvery(500 * MS, 3 * SECOND);
    auto probes = d.of(LifeEffectKind::SendProbe);
    EXPECT_EQ(probes.size(), size_t{4});
    EXPECT(probes.back().atUs < SECOND);
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    const uint16_t id = probes[2].effect.probeId;
    d.life.onProbeAck(static_cast<uint16_t>(id + 40), 1472);
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    d.life.onProbeAck(id, 1473);
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    d.life.onProbeAck(id, 1472);
    EXPECT_EQ(d.life.datagramLimit(), 1472U);
    d.life.onProbeAck(id, 100);
    EXPECT_EQ(d.life.datagramLimit(), 1472U);

    TEST("path size: an answer stops the series");
    Driver quick;
    quick.open();
    quick.runUntil(1 * MS);
    quick.life.onProbeAck(quick.log.back().effect.probeId, 1472);
    quick.hearEvery(500 * MS, 2 * SECOND);
    EXPECT_EQ(quick.of(LifeEffectKind::SendProbe).size(), size_t{1});

    TEST("path size: a series that none answers is sent again after 5 s, 10, 20, 40, and each 60");
    Driver deaf;
    deaf.open();
    deaf.hearEvery(500 * MS, 220 * SECOND);
    const auto tried = deaf.of(LifeEffectKind::SendProbe);
    uint64_t startsUs = 0;
    size_t probe = 0;
    for (const uint64_t wait : {5, 10, 20, 40, 60, 60}) {
        for (uint64_t i = 0; i < 4 && probe < tried.size(); i++, probe++) {
            EXPECT_EQ(tried[probe].atUs, startsUs + i * 250 * MS);
        }
        startsUs += 750 * MS + wait * SECOND;
    }
    EXPECT_EQ(probe, size_t{24});

    TEST("path size: one of a later series that is answered opens the path and ends them");
    deaf.life.onProbeAck(tried[4].effect.probeId, 1472); // a series that is over
    EXPECT_EQ(deaf.life.datagramLimit(), 1200U);
    deaf.life.onProbeAck(tried.back().effect.probeId, 1472);
    EXPECT_EQ(deaf.life.datagramLimit(), 1472U);
    deaf.hearEvery(500 * MS, 400 * SECOND);
    EXPECT_EQ(deaf.of(LifeEffectKind::SendProbe).size(), tried.size());

    TEST("path size: another address is waited for from 5 s again");
    deaf.take(deaf.life.onProven(deaf.nowUs));
    const uint64_t movedUs = deaf.nowUs;
    deaf.hearEvery(500 * MS, movedUs + 7 * SECOND);
    const auto there = deaf.of(LifeEffectKind::SendProbe);
    EXPECT_EQ(there.size(), tried.size() + 8);
    EXPECT_EQ(there[tried.size() + 4].atUs, movedUs + 5'750 * MS);

    TEST("path size: falls back when large datagrams vanish, and probes again later");
    d.life.onLargeDatagramsVanish(d.nowUs);
    const uint64_t fellUs = d.nowUs;
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    d.life.onProbeAck(id, 1472); // an answer from before the fall
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    d.life.onLargeDatagramsVanish(d.nowUs + 1); // already back: the wait does not start over
    d.hearEvery(500 * MS, fellUs + 8 * SECOND);
    probes = d.of(LifeEffectKind::SendProbe);
    EXPECT_EQ(probes.size(), size_t{8});
    EXPECT_EQ(probes[4].atUs, fellUs + 5 * SECOND);
    d.life.onProbeAck(probes[7].effect.probeId, 1472);
    EXPECT_EQ(d.life.datagramLimit(), 1472U);

    TEST("path size: another address is another path, and is probed from the start");
    d.take(d.life.onProven(d.nowUs));
    EXPECT_EQ(d.life.datagramLimit(), 1200U);
    EXPECT_EQ(d.of(LifeEffectKind::StartMedia).size(), size_t{1});
    const size_t probed = d.of(LifeEffectKind::SendProbe).size();
    d.hearEvery(500 * MS, d.nowUs + 2 * SECOND);
    EXPECT_EQ(d.of(LifeEffectKind::SendProbe).size(), probed + 4);

    TEST("path size: a sound-only stream probes nothing until it gains a picture");
    Driver sound(false);
    sound.open();
    sound.hearEvery(SECOND, 5 * SECOND);
    EXPECT(sound.of(LifeEffectKind::SendProbe).empty());
    sound.life.setPicture(true, INTERVAL_US, sound.nowUs);
    sound.hearEvery(SECOND, 7 * SECOND);
    EXPECT_EQ(sound.of(LifeEffectKind::SendProbe).size(), size_t{4});
    EXPECT(!sound.of(LifeEffectKind::SendIdle).empty());
}

void testIdle() {
    TEST("idle: one frame interval after the last frame, then every 100 ms, and none between");
    Driver d;
    d.open();
    for (uint64_t t = 0; t < 500 * MS; t += 16 * MS) {
        d.runUntil(t);
        d.life.onFrameSent(d.nowUs);
    }
    EXPECT(d.of(LifeEffectKind::SendIdle).empty());
    const uint64_t last = d.nowUs;
    d.runUntil(last + 350 * MS);
    const auto idles = d.of(LifeEffectKind::SendIdle);
    EXPECT_EQ(idles.size(), size_t{4});
    EXPECT_EQ(idles[0].atUs, last + INTERVAL_US);
    EXPECT_EQ(idles[1].atUs, last + INTERVAL_US + 100 * MS);
    EXPECT_EQ(int{idles[0].effect.idleState}, int{IDLE_STATE_UNCHANGED});

    TEST("idle: a stream with no picture gets one every 100 ms for as long as it lives");
    Driver sound(false);
    sound.open();
    sound.hearEvery(SECOND, 3 * SECOND);
    const auto alive = sound.of(LifeEffectKind::SendIdle);
    EXPECT_EQ(alive.size(), size_t{30});
    for (size_t i = 1; i < alive.size(); i++) {
        EXPECT_EQ(alive[i].atUs - alive[i - 1].atUs, 100 * MS);
    }

    TEST("idle: a blocked screen is no news to a stream with no picture");
    sound.life.setPictureBlocked(true);
    sound.hearEvery(SECOND, 4 * SECOND);
    EXPECT_EQ(int{sound.of(LifeEffectKind::SendIdle).back().effect.idleState},
              int{IDLE_STATE_UNCHANGED});

    TEST("idle: says when the screen cannot be captured");
    d.life.setPictureBlocked(true);
    d.runUntil(last + 450 * MS);
    EXPECT_EQ(int{d.of(LifeEffectKind::SendIdle).back().effect.idleState}, int{IDLE_STATE_BLOCKED});
}

void testSilence() {
    TEST("silence: pauses at 2 s, sends nothing, and a datagram starts the media again");
    Driver d;
    d.open();
    d.runUntil(1999 * MS);
    EXPECT(d.life.state() == LifeState::Live);
    d.runUntil(2 * SECOND);
    EXPECT(d.life.state() == LifeState::Paused);
    EXPECT_EQ(d.of(LifeEffectKind::PauseMedia).size(), size_t{1});
    const size_t quiet = d.log.size();
    d.runUntil(9 * SECOND);
    EXPECT_EQ(d.log.size(), quiet);
    d.take(d.life.onDatagram(d.nowUs));
    EXPECT(d.life.state() == LifeState::Live);
    EXPECT_EQ(d.of(LifeEffectKind::StartMedia).size(), size_t{2});

    TEST("silence: backward clock sample never wraps unsigned subtraction");
    {
        Driver back;
        back.nowUs = 5 * SECOND;
        back.open();
        EXPECT(back.life.state() == LifeState::Live);
        EXPECT(back.life.tick(4 * SECOND).empty());
        EXPECT(back.life.state() == LifeState::Live);
        back.runUntil(7 * SECOND);
        EXPECT(back.life.state() == LifeState::Paused);
        EXPECT(back.life.tick(4 * SECOND).empty());
        EXPECT(back.life.state() == LifeState::Paused);
    }

    TEST("silence: ends as viewerLost 10 s after the last datagram");
    const uint64_t heard = d.nowUs;
    d.runUntil(heard + 20 * SECOND);
    const auto ends = d.of(LifeEffectKind::SendEnd);
    EXPECT_EQ(ends.size(), size_t{3});
    EXPECT_EQ(ends[0].atUs, heard + 10 * SECOND);
    EXPECT(ends[0].effect.reason == EndReason::ViewerLost);
}

void testEnding() {
    TEST("ending: END three times 20 ms apart, the first at once, and then it is closed");
    Driver d;
    d.open();
    d.runUntil(300 * MS);
    d.take(d.life.end(EndReason::TakenOver, d.nowUs));
    EXPECT(!d.life.accepts());
    d.take(d.life.end(EndReason::Shutdown, d.nowUs)); // the first reason stands
    d.take(d.life.onDatagram(d.nowUs));
    d.runUntil(SECOND);
    const auto ends = d.of(LifeEffectKind::SendEnd);
    EXPECT_EQ(ends.size(), size_t{3});
    for (size_t i = 0; i < ends.size(); i++) {
        EXPECT_EQ(ends[i].atUs, 300 * MS + i * 20 * MS);
        EXPECT(ends[i].effect.reason == EndReason::TakenOver);
    }
    EXPECT(d.log.back().effect.kind == LifeEffectKind::Closed);
    EXPECT(d.life.state() == LifeState::Ended);
    EXPECT(!d.life.nextDueUs().has_value());
    EXPECT(d.life.tick(9 * SECOND).empty());
    EXPECT_EQ(d.of(LifeEffectKind::StartMedia).size(), size_t{1});
}

} // namespace

int main() {
    return satellite::test::runMain("test_stream_life", [] {
        testOpening();
        testPathProbing();
        testIdle();
        testSilence();
        testEnding();
    });
}
