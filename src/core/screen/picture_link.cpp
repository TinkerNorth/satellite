// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/picture_link.h"

#include <algorithm>
#include <utility>

namespace satellite::screen {

namespace {

int64_t ticksNow() noexcept { return PictureLink::Clock::now().time_since_epoch().count(); }

} // namespace

// ---- the ring ------------------------------------------------------------------

PictureRing::PictureRing(uint32_t maxFrameBytes) : maxFrameBytes_(maxFrameBytes) {
    // Pre-touch the opening 256 KiB of each cell (one byte per 4 KiB page) so the
    // first keyframes on the hot encode/send path do not incur OS minor page faults.
    constexpr size_t PRETOUCH_LIMIT = size_t{256} * 1024U;
    constexpr size_t PAGE_STEP = 4096U;
    const size_t pretouchBytes = std::min<size_t>(maxFrameBytes, PRETOUCH_LIMIT);
    for (Cell& cell : cells_) {
        cell.bytes = std::make_unique_for_overwrite<uint8_t[]>(maxFrameBytes);
        for (size_t off = 0; off < pretouchBytes; off += PAGE_STEP) { cell.bytes[off] = 0U; }
    }
}

PictureRing::Cell* PictureRing::claim() noexcept {
    const uint64_t head = published_.value.load(std::memory_order_relaxed);
    if (head - released_.value.load(std::memory_order_acquire) >= CELLS) return nullptr;
    return &at(head);
}

void PictureRing::publish() noexcept {
    published_.value.store(published_.value.load(std::memory_order_relaxed) + 1,
                           std::memory_order_release);
}

bool PictureRing::any() const noexcept {
    return published_.value.load(std::memory_order_acquire) != taken_;
}

bool PictureRing::hasFreeSlot() const noexcept {
    const uint64_t head = published_.value.load(std::memory_order_acquire);
    const uint64_t tail = released_.value.load(std::memory_order_acquire);
    return (head - tail) < CELLS;
}

const PictureRing::Cell* PictureRing::next() const noexcept {
    return any() ? &at(taken_) : nullptr;
}

void PictureRing::take() noexcept {
    taken_++;
    if (taken_ > KEPT) released_.value.store(taken_ - KEPT, std::memory_order_release);
}

const PictureRing::Cell* PictureRing::kept(uint32_t frame) const noexcept {
    const uint64_t oldest = taken_ > KEPT ? taken_ - KEPT : 0;
    // The newest first: a frame that was dropped before it was sent shares its
    // number with the one that was.
    for (uint64_t position = taken_; position > oldest; position--) {
        if (at(position - 1).frame == frame) return &at(position - 1);
    }
    return nullptr;
}

// ---- the order -----------------------------------------------------------------

bool PictureOrders::leaveReady(State to) noexcept {
    for (State ready : {State::ReadyAtOnce, State::ReadyForNext}) {
        if (state_.compare_exchange_strong(ready, to, std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

bool PictureOrders::offer(const PictureOrder& order) noexcept {
    // Only the sender makes an order ready, so one that is neither ready nor out is
    // not there at all.
    if (!leaveReady(State::Writing) && out()) return false;
    order_ = order;
    state_.store(madeAtOnce(order.kind) ? State::ReadyAtOnce : State::ReadyForNext,
                 std::memory_order_release);
    return true;
}

bool PictureOrders::withdraw() noexcept { return leaveReady(State::Empty) || !out(); }

std::optional<PictureOrder> PictureOrders::take(bool fresh) noexcept {
    State ready = State::ReadyAtOnce;
    if (state_.compare_exchange_strong(ready, State::Taken, std::memory_order_acq_rel,
                                       std::memory_order_relaxed)) {
        return order_;
    }
    ready = State::ReadyForNext;
    if (fresh && state_.compare_exchange_strong(ready, State::Taken, std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
        return order_;
    }
    return std::nullopt;
}

// ---- the pipeline's side ---------------------------------------------------------

std::optional<PictureOrder> PictureLink::takeOrder(bool fresh) noexcept {
    const std::optional<PictureOrder> order = orders_.take(fresh);
    if (!order) return order;
    orderMaxBytes_ = std::min(order->maxBytes, ring_.maxFrameBytes());
    unshown_ = unshown_ || fresh;
    takenAt_.store(ticksNow(), std::memory_order_release);
    return order;
}

void PictureLink::give(Answer answer) noexcept {
    // A keyframe that cannot be sent is owed still, or an encoder that only ever gives
    // such ones would never be found out.
    if (answer == Answer::Picture) keyframeAskedAt_.store(0, std::memory_order_release);
    keyframeRefused_.store(answer != Answer::Picture, std::memory_order_release);
    takenAt_.store(0, std::memory_order_release);
    answer_.store(static_cast<uint8_t>(answer), std::memory_order_seq_cst);
    if (sender_.wake != nullptr) sender_.wake(sender_.target);
}

void PictureLink::onPicture(const EncodedPicture& picture) noexcept {
    if (!orders_.out()) return;
    // The sender takes a frame before it gives the next order, so a cell is free.
    PictureRing::Cell* cell = ring_.claim();
    if (picture.annexB.empty()) {
        give(Answer::Empty);
        return;
    }
    if (picture.annexB.size() > orderMaxBytes_ || cell == nullptr) {
        give(Answer::TooLarge);
        return;
    }
    std::copy(picture.annexB.begin(), picture.annexB.end(), cell->bytes.get());
    cell->size = static_cast<uint32_t>(picture.annexB.size());
    cell->frame = picture.frame;
    cell->refFrame = picture.refFrame;
    cell->captureWaitUs = picture.captureWaitUs;
    cell->encodeUs = picture.encodeUs;
    cell->hdr10 = picture.hdr10;
    cell->chroma444 = picture.chroma444;
    cell->changed = std::exchange(unshown_, false);
    cell->capturedAt = picture.capturedAt;
    ring_.publish();
    give(Answer::Picture);
}

void PictureLink::onCannot() noexcept {
    if (orders_.out()) give(Answer::Cannot);
}

void PictureLink::onLeftOut() noexcept {
    if (orders_.out()) give(Answer::LeftOut);
}

void PictureLink::onBlocked(bool blocked) noexcept {
    // The time the screen was blocked is not time the pipeline owed.
    int64_t askedAt = keyframeAskedAt_.load(std::memory_order_acquire);
    // Only over the time it was: the sender may have withdrawn the order in between,
    // and a time put back then would be owed by nobody.
    if (!blocked && askedAt != 0) {
        keyframeAskedAt_.compare_exchange_strong(askedAt, ticksNow(), std::memory_order_acq_rel,
                                                 std::memory_order_relaxed);
    }
    if (blocked_.exchange(blocked, std::memory_order_seq_cst) == blocked) return;
    if (sender_.wake != nullptr) sender_.wake(sender_.target);
}

void PictureLink::onFailed(PictureStage stage, int64_t code) noexcept {
    failedCode_.store(code, std::memory_order_relaxed);
    failedStage_.store(static_cast<uint8_t>(static_cast<uint8_t>(stage) + 1),
                       std::memory_order_release);
}

// ---- the send thread's side --------------------------------------------------------

PictureLink::Answer PictureLink::answer() noexcept {
    const auto answer = static_cast<Answer>(answer_.exchange(0, std::memory_order_acq_rel));
    if (answer == Answer::None) return answer;
    standing_ = false;
    orders_.settle();
    return answer;
}

void PictureLink::offer(const PictureOrder& order) noexcept {
    if (standing_ && order == offered_) return;
    const bool keyframe = order.kind == PictureOrderKind::Keyframe;
    // Before the order stands: its answer may come before offer returns.
    const bool asks = keyframe && keyframeAskedAt_.load(std::memory_order_acquire) == 0;
    if (asks) {
        keyframeRefused_.store(false, std::memory_order_release);
        keyframeAskedAt_.store(ticksNow(), std::memory_order_release);
    }
    if (!orders_.offer(order)) {
        if (asks) keyframeAskedAt_.store(0, std::memory_order_release);
        return;
    }
    if (!keyframe) keyframeAskedAt_.store(0, std::memory_order_release);
    offered_ = order;
    standing_ = true;
    port_.orderChanged();
}

bool PictureLink::withdraw() noexcept {
    if (!standing_) return true;
    if (!orders_.withdraw()) return false;
    standing_ = false;
    keyframeAskedAt_.store(0, std::memory_order_release);
    return true;
}

void PictureLink::giveUp() noexcept { gaveUp_.store(true, std::memory_order_release); }

// ---- the watcher's side ------------------------------------------------------------

std::optional<PictureLink::Failure> PictureLink::failure() const noexcept {
    const uint8_t stage = failedStage_.load(std::memory_order_acquire);
    if (stage != 0) {
        return Failure{static_cast<PictureStage>(stage - 1),
                       failedCode_.load(std::memory_order_relaxed), false};
    }
    if (gaveUp_.load(std::memory_order_acquire)) return Failure{PictureStage::Encode, 0, true};
    return std::nullopt;
}

std::optional<PictureLink::Owed> PictureLink::owed(Clock::time_point now) const noexcept {
    if (blocked()) return std::nullopt;
    const int64_t takenAt = takenAt_.load(std::memory_order_acquire);
    if (takenAt != 0) {
        return Owed{now - Clock::time_point{Clock::duration(takenAt)}, PictureStage::Encode};
    }
    const int64_t askedAt = keyframeAskedAt_.load(std::memory_order_acquire);
    if (askedAt == 0) return std::nullopt;
    const bool refused = keyframeRefused_.load(std::memory_order_acquire);
    return Owed{now - Clock::time_point{Clock::duration(askedAt)},
                refused ? PictureStage::Encode : PictureStage::Capture};
}

} // namespace satellite::screen
