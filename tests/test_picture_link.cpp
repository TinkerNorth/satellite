// SPDX-License-Identifier: LGPL-3.0-or-later
// Orders one way and frames the other, between a pipeline's thread and the
// sender's: one order out at a time, whole frames, and nothing lost or repeated.
#include "core/screen/picture_link.h"
#include "screen_test_support.h"
#include "test_util.h"

#include <atomic>
#include <thread>

using namespace satellite::screen;
using namespace satellite::screen::test;
using namespace std::chrono_literals;

namespace {

constexpr uint32_t MAX_BYTES = 4096;

class QuietPort final : public IPicturePort {
  public:
    PictureSupport support() override { return {}; }
    PictureStartResult start(const PictureStart&, IPictureSink&) override { return {}; }
    void stop() override {}
    void setChangeCallback(std::function<void()> /*changed*/) override {}
    void orderChanged() noexcept override { changes++; }
    std::atomic<int> changes{0};
};

PictureOrder orderFor(uint32_t frame, PictureOrderKind kind = PictureOrderKind::Next) {
    PictureOrder order;
    order.kind = kind;
    order.frame = frame;
    order.refFrame = kind == PictureOrderKind::Keyframe ? 0 : frame - 1;
    order.maxBytes = MAX_BYTES;
    return order;
}

EncodedPicture encoded(const PictureOrder& order, const Bytes& bytes) {
    EncodedPicture picture;
    picture.annexB = bytes;
    picture.frame = order.frame;
    picture.refFrame = order.refFrame;
    picture.capturedAt = PictureLink::Clock::now();
    return picture;
}

void testOneOrderAtATime() {
    TEST("an order is taken once, and the next one waits for the answer");
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    EXPECT(!link.takeOrder(true));
    link.offer(orderFor(1, PictureOrderKind::Keyframe));
    EXPECT_EQ(port.changes.load(), 1);
    const PictureOrder first = need(link.takeOrder(true));
    EXPECT_EQ(first.frame, 1U);
    EXPECT(!link.takeOrder(true));
    link.offer(orderFor(1));
    EXPECT(!link.takeOrder(true));
    EXPECT(link.answer() == PictureLink::Answer::None);
    const Bytes bytes = pattern(900, 1);
    link.onPicture(encoded(first, bytes));
    EXPECT(link.answer() == PictureLink::Answer::Picture);
    const PictureRing::Cell* cell = link.ring().next();
    EXPECT(cell != nullptr && Bytes(cell->annexB().begin(), cell->annexB().end()) == bytes);
    link.ring().take();
    link.offer(orderFor(2));
    EXPECT_EQ(need(link.takeOrder(true)).frame, 2U);

    TEST("an order nobody took is replaced or withdrawn, and the same one says nothing twice");
    PictureLink other(MAX_BYTES, port, {});
    other.offer(orderFor(1, PictureOrderKind::Keyframe));
    port.changes = 0;
    other.offer(orderFor(1, PictureOrderKind::Keyframe));
    EXPECT_EQ(port.changes.load(), 0);
    PictureOrder smaller = orderFor(1, PictureOrderKind::Keyframe);
    smaller.targetBytes = 77;
    other.offer(smaller);
    EXPECT_EQ(need(other.takeOrder(true)).targetBytes, 77U);
    PictureLink third(MAX_BYTES, port, {});
    third.offer(orderFor(1));
    third.withdraw();
    EXPECT(!third.takeOrder(true));
    third.offer(orderFor(1));
    EXPECT(third.takeOrder(true).has_value());

    TEST("with nothing new on the screen only an order made at once is given");
    PictureLink still(MAX_BYTES, port, {});
    still.offer(orderFor(2));
    EXPECT(!still.takeOrder(false));
    still.offer(orderFor(2, PictureOrderKind::Again));
    EXPECT(still.takeOrder(false).has_value());

    TEST("a picture nobody ordered goes nowhere");
    PictureLink unasked(MAX_BYTES, port, {});
    unasked.onPicture(encoded(orderFor(1), bytes));
    unasked.onCannot();
    EXPECT(!unasked.answered());
}

void testOtherAnswers() {
    TEST("a frame over the order's limit is dropped and said; so is one the encoder cannot make");
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    PictureOrder order = orderFor(1, PictureOrderKind::Keyframe);
    order.maxBytes = 100;
    link.offer(order);
    link.onPicture(encoded(need(link.takeOrder(true)), Bytes(101)));
    EXPECT(link.answer() == PictureLink::Answer::TooLarge);
    EXPECT(link.ring().next() == nullptr);
    link.offer(orderFor(1, PictureOrderKind::Repair));
    EXPECT(link.takeOrder(true).has_value());
    link.onCannot();
    EXPECT(link.answer() == PictureLink::Answer::Cannot);

    TEST("an encoder that gave nothing is not one that gave too much");
    link.offer(orderFor(1, PictureOrderKind::Keyframe));
    link.onPicture(encoded(need(link.takeOrder(true)), Bytes()));
    EXPECT(link.answer() == PictureLink::Answer::Empty);
    EXPECT(link.ring().next() == nullptr);

    TEST("an encoder that says it left one out is told from one that gave nothing");
    link.offer(orderFor(1, PictureOrderKind::Keyframe));
    EXPECT(link.takeOrder(true).has_value());
    link.onLeftOut();
    EXPECT(link.answer() == PictureLink::Answer::LeftOut);
    EXPECT(link.ring().next() == nullptr);

    TEST("a pipeline that stopped by itself says where and why");
    EXPECT(!link.failure());
    link.onFailed(PictureStage::Encode, -17);
    const std::optional<PictureLink::Failure> failure = link.failure();
    EXPECT(failure && failure->stage == PictureStage::Encode && failure->code == -17);
}

void testChanged() {
    TEST("a frame says whether it shows what no frame before it did");
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    for (const bool fresh : {true, false, true}) {
        link.offer(orderFor(1, PictureOrderKind::Again));
        link.onPicture(encoded(need(link.takeOrder(fresh)), Bytes(10)));
        EXPECT(link.answer() == PictureLink::Answer::Picture);
        EXPECT_EQ(link.ring().next()->changed, fresh);
        link.ring().take();
    }

    TEST("a new picture that was left out is still new in the frame that shows it");
    for (const bool shown : {false, true, false}) {
        link.offer(orderFor(1, PictureOrderKind::Again));
        const PictureOrder order = need(link.takeOrder(!shown));
        if (shown) {
            link.onPicture(encoded(order, Bytes(10)));
            EXPECT(link.answer() == PictureLink::Answer::Picture);
            EXPECT(link.ring().next()->changed);
            link.ring().take();
        } else {
            link.onLeftOut();
            EXPECT(link.answer() == PictureLink::Answer::LeftOut);
        }
    }
}

void testKeptFrames() {
    TEST("the last four frames sent stay readable while the next ones are written");
    PictureRing ring(MAX_BYTES);
    for (uint32_t frame = 1; frame <= 40; frame++) {
        PictureRing::Cell* cell = ring.claim();
        EXPECT(cell != nullptr);
        if (cell == nullptr) return;
        const Bytes bytes = pattern(100 + frame, frame);
        std::copy(bytes.begin(), bytes.end(), cell->bytes.get());
        cell->size = static_cast<uint32_t>(bytes.size());
        cell->frame = frame;
        ring.publish();
        EXPECT(ring.kept(frame) == nullptr);
        ring.take();
        for (uint32_t back = 0; back < 4 && back < frame; back++) {
            const PictureRing::Cell* kept = ring.kept(frame - back);
            EXPECT(kept != nullptr && Bytes(kept->annexB().begin(), kept->annexB().end()) ==
                                          pattern(100 + frame - back, frame - back));
        }
        if (frame > 4) EXPECT(ring.kept(frame - 4) == nullptr);
    }

    TEST("a frame made again under a dropped one's number is the one that is kept");
    PictureRing twice(MAX_BYTES);
    for (const uint32_t bytes : {10U, 20U}) {
        PictureRing::Cell* cell = twice.claim();
        if (cell == nullptr) return;
        cell->frame = 5;
        cell->size = bytes;
        twice.publish();
        twice.take();
    }
    EXPECT(twice.kept(5) != nullptr && twice.kept(5)->size == 20);

    TEST("a full ring gives no cell and overwrites nothing");
    int more = 0;
    while (ring.claim() != nullptr) {
        ring.publish();
        more++;
    }
    EXPECT_EQ(more, 4);
    EXPECT(ring.kept(37) != nullptr);
}

void testWhatIsOwed() {
    TEST("owed: a keyframe since it was asked, any order since it was taken, and nothing else");
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    const auto later = [] { return PictureLink::Clock::now() + 2s; };
    EXPECT(!link.owed(later()));
    link.offer(orderFor(1));
    EXPECT(!link.owed(later()));
    link.offer(orderFor(1, PictureOrderKind::Keyframe));
    auto owed = link.owed(later());
    EXPECT(owed && owed->waited > 1s && owed->stage == PictureStage::Capture);
    const PictureOrder order = need(link.takeOrder(true));
    owed = link.owed(later());
    EXPECT(owed && owed->stage == PictureStage::Encode);
    link.onPicture(encoded(order, Bytes(10)));
    EXPECT(!link.owed(later()));

    TEST("owed: a changed keyframe order does not start the clock again");
    PictureLink patient(MAX_BYTES, port, {});
    patient.offer(orderFor(1, PictureOrderKind::Keyframe));
    std::this_thread::sleep_for(20ms);
    PictureOrder smaller = orderFor(1, PictureOrderKind::Keyframe);
    smaller.targetBytes = 5;
    patient.offer(smaller);
    owed = patient.owed(PictureLink::Clock::now());
    EXPECT(owed && owed->waited >= 20ms);

    TEST("owed: a blocked screen owes nothing, and the time it was blocked does not count");
    patient.onBlocked(true);
    EXPECT(!patient.owed(later()));
    std::this_thread::sleep_for(20ms);
    const auto unblockedAt = PictureLink::Clock::now();
    patient.onBlocked(false);
    owed = patient.owed(PictureLink::Clock::now());
    EXPECT(owed && owed->waited <= PictureLink::Clock::now() - unblockedAt);
}

void testOwedThroughRefusals() {
    TEST("owed: an answer that cannot be sent leaves the keyframe owed, since it was first asked");
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    const auto askedAt = PictureLink::Clock::now();
    for (const size_t bytes : {size_t{0}, size_t{MAX_BYTES + 1}, size_t{0}}) {
        link.offer(orderFor(1, PictureOrderKind::Keyframe));
        link.onPicture(encoded(need(link.takeOrder(true)), Bytes(bytes)));
        EXPECT(link.answer() != PictureLink::Answer::Picture);
        std::this_thread::sleep_for(10ms);
        link.offer(orderFor(1, PictureOrderKind::Keyframe));
        const auto now = PictureLink::Clock::now();
        const auto owed = link.owed(now);
        EXPECT(owed && owed->waited >= 10ms && owed->waited <= now - askedAt);
        link.onPicture(encoded(need(link.takeOrder(true)), Bytes(bytes)));
        EXPECT(link.answer() != PictureLink::Answer::Picture);
    }
    link.offer(orderFor(1, PictureOrderKind::Keyframe));
    EXPECT(link.takeOrder(true).has_value());
    link.onLeftOut();
    EXPECT(link.answer() == PictureLink::Answer::LeftOut);
    const auto owed = link.owed(PictureLink::Clock::now());
    EXPECT(owed && owed->waited >= 30ms);

    TEST("owed: it is the encoder that answered so, and a keyframe asked later is the screen's");
    EXPECT(owed && owed->stage == PictureStage::Encode);
    link.offer(orderFor(1, PictureOrderKind::Keyframe));
    link.onPicture(encoded(need(link.takeOrder(true)), Bytes(10)));
    EXPECT(link.answer() == PictureLink::Answer::Picture);
    EXPECT(!link.owed(PictureLink::Clock::now()));
    link.offer(orderFor(2, PictureOrderKind::Keyframe));
    const auto next = link.owed(PictureLink::Clock::now());
    EXPECT(next && next->stage == PictureStage::Capture);
}

void testUnblockedWhileWithdrawn() {
    TEST("owed: a screen unblocked as the order is withdrawn owes nothing afterwards");
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    std::atomic<uint32_t> turns{0};
    std::atomic<bool> stop{false};
    std::thread pipeline([&] {
        while (!stop.load(std::memory_order_acquire)) {
            link.onBlocked(false);
            turns.fetch_add(1, std::memory_order_acq_rel);
        }
    });
    uint32_t owedAfter = 0;
    for (int i = 0; i < 200'000; i++) {
        link.offer(orderFor(1, PictureOrderKind::Keyframe));
        link.withdraw();
        if (i % 64 != 0) continue;
        // One whole call that began after the order had gone.
        const uint32_t seen = turns.load(std::memory_order_acquire);
        while (turns.load(std::memory_order_acquire) - seen < 2) std::this_thread::yield();
        if (link.owed(PictureLink::Clock::now() + 2s)) owedAfter++;
    }
    stop.store(true, std::memory_order_release);
    pipeline.join();
    EXPECT_EQ(owedAfter, 0U);
}

void testTwoThreads() {
    TEST("two threads: every frame ordered arrives once, whole, whatever is offered meanwhile");
    constexpr uint32_t FRAMES = 20000;
    QuietPort port;
    PictureLink link(MAX_BYTES, port, {});
    std::atomic<bool> stop{false};
    std::thread pipeline([&] {
        while (!stop.load(std::memory_order_acquire)) {
            const std::optional<PictureOrder> order = link.takeOrder(true);
            if (!order) {
                std::this_thread::yield();
                continue;
            }
            // The size tells the order's two halves belong together.
            EXPECT_EQ(order->targetBytes % 1000, order->frame % 1000);
            const Bytes bytes(64 + order->frame % 512, static_cast<uint8_t>(order->frame % 251));
            link.onPicture(encoded(*order, bytes));
        }
    });
    uint32_t wrong = 0;
    for (uint32_t frame = 1; frame <= FRAMES; frame++) {
        uint32_t salt = 0;
        while (!link.answered()) {
            PictureOrder order = orderFor(frame);
            order.targetBytes = frame % 1000 + 1000 * (++salt % 100);
            link.offer(order);
            if (salt % 7 == 0) link.withdraw();
            if (salt % 64 == 0) std::this_thread::yield();
        }
        if (link.answer() != PictureLink::Answer::Picture) wrong++;
        const PictureRing::Cell* cell = link.ring().next();
        const Bytes expected(64 + frame % 512, static_cast<uint8_t>(frame % 251));
        const bool whole = cell != nullptr && cell->frame == frame &&
                           Bytes(cell->annexB().begin(), cell->annexB().end()) == expected;
        if (!whole) wrong++;
        if (cell != nullptr) link.ring().take();
    }
    stop.store(true, std::memory_order_release);
    pipeline.join();
    EXPECT_EQ(wrong, 0U);
}

} // namespace

int main() {
    return satellite::test::runMain("test_picture_link", [] {
        testOneOrderAtATime();
        testOtherAnswers();
        testChanged();
        testKeptFrames();
        testWhatIsOwed();
        testOwedThroughRefusals();
        testUnblockedWhileWithdrawn();
        testTwoThreads();
    });
}
