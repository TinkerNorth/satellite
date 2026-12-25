// SPDX-License-Identifier: LGPL-3.0-or-later

// What every picture adapter owes, whatever it captures and encodes with: held against
// the synthetic picture here and against each real one by its own tests.
#pragma once

#include "core/screen/picture_port.h"
#include "test_util.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>

namespace satellite::screen::test {

// Hands out one order at a time and keeps what answered it.
class OneOrderSink final : public IPictureSink {
  public:
    struct Answer {
        uint32_t frame = 0;
        uint32_t refFrame = 0;
        size_t bytes = 0;
        std::chrono::steady_clock::time_point capturedAt;
        bool cannot = false;
    };

    // Nothing within a generous time is an empty answer.
    std::optional<Answer> ask(IPicturePort& port, const PictureOrder& order) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            order_ = order;
            answer_.reset();
        }
        port.orderChanged();
        std::unique_lock<std::mutex> lock(mutex_);
        answered_.wait_for(lock, std::chrono::seconds(30), [this] { return answer_.has_value(); });
        return answer_;
    }

    std::optional<PictureOrder> takeOrder(bool fresh) noexcept override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!order_ || (!fresh && !madeAtOnce(order_->kind))) return std::nullopt;
        return std::exchange(order_, std::nullopt);
    }
    void onPicture(const EncodedPicture& picture) noexcept override {
        give({picture.frame, picture.refFrame, picture.annexB.size(), picture.capturedAt, false});
    }
    void onCannot() noexcept override { give({0, 0, 0, {}, true}); }
    // An answer without bytes: nothing here asks for so little that one has to be left out.
    void onLeftOut() noexcept override { give({}); }
    void onBlocked(bool /*blocked*/) noexcept override {}
    void onFailed(PictureStage /*stage*/, int64_t /*code*/) noexcept override {}

  private:
    void give(const Answer& answer) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            answer_ = answer;
        }
        answered_.notify_all();
    }
    std::mutex mutex_;
    std::condition_variable answered_;
    std::optional<PictureOrder> order_;
    std::optional<Answer> answer_;
};

// `port` was started with `sink`, and its screen stands still.
inline void expectTheLastPictureAgain(IPicturePort& port, OneOrderSink& sink) {
    // A few datagrams: nothing in the picture moved.
    constexpr size_t SMALL = size_t{4} * 1200;
    PictureOrder order;
    order.kind = PictureOrderKind::Keyframe;
    order.frame = 1;
    order.targetBytes = 60'000;
    order.maxBytes = 1'000'000;
    order.bitsPerSecond = 30'000'000;
    const auto shown = sink.ask(port, order);
    EXPECT(shown && !shown->cannot && shown->bytes > 0);
    if (!shown) return;
    for (uint32_t frame = 2; frame <= 17; frame++) {
        order.kind = PictureOrderKind::Again;
        order.frame = frame;
        order.refFrame = frame - 1;
        const auto again = sink.ask(port, order);
        EXPECT(again && !again->cannot);
        if (!again) return;
        EXPECT_EQ(again->frame, frame);
        EXPECT_EQ(again->refFrame, frame - 1);
        EXPECT(again->capturedAt == shown->capturedAt);
        EXPECT_TELLING(again->bytes > 0 && again->bytes <= SMALL, again->bytes << " bytes");
    }
}

} // namespace satellite::screen::test
