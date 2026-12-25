// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/viewer_pace.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint64_t SLOWEST_US = 1'000'000; // a frame a second, whatever was measured

} // namespace

std::optional<uint64_t> ViewerPace::decodeUs(uint64_t nowUs) const noexcept {
    uint64_t sum = 0;
    uint64_t count = 0;
    for (const Sample& sample : samples_) {
        if (sample.tookUs == 0 || nowUs - sample.atUs > SAMPLE_LASTS_US) continue;
        sum += sample.tookUs;
        count++;
    }
    if (count == 0) return std::nullopt;
    return sum / count;
}

void ViewerPace::setInterval(uint64_t us) noexcept {
    intervalUs_ = std::max(streamUs_, static_cast<uint32_t>(std::min(us, SLOWEST_US)));
    // There is nothing to step to from here, so the next time starts afresh.
    if (intervalUs_ == streamUs_) waitUs_ = FIRST_WAIT_US;
}

void ViewerPace::turnBehind() noexcept {
    if (intervalUs_ == streamUs_) return;
    setInterval(beforeStepUs_);
    waitUs_ = std::min(waitUs_ * 2, LONGEST_WAIT_US);
}

void ViewerPace::turnInTime(uint64_t nowUs) noexcept {
    if (const std::optional<uint64_t> took = decodeUs(nowUs)) setInterval(*took + *took / 10);
    beforeStepUs_ = intervalUs_;
    steppedUs_ = nowUs;
}

void ViewerPace::onReport(uint32_t ackFrame, bool behind, uint64_t nowUs) noexcept {
    stepCloser(nowUs);
    if (ackFrame > ackFrame_) {
        ackFrame_ = ackFrame;
        // Only a decoder with a frame waiting shows how long one takes: any other may
        // have been waiting for the frame.
        if (lastMove_ && lastMove_->behind && nowUs > lastMove_->atUs) {
            samples_[nextSample_] = {nowUs, nowUs - lastMove_->atUs};
            nextSample_ = (nextSample_ + 1) % samples_.size();
        }
        lastMove_ = Move{nowUs, behind};
    }
    if (behind == behind_) return;
    behind_ = behind;
    if (behind) {
        turnBehind();
    } else {
        turnInTime(nowUs);
    }
}

void ViewerPace::stepCloser(uint64_t nowUs) noexcept {
    while (!behind_ && intervalUs_ > streamUs_ && nowUs - steppedUs_ >= waitUs_) {
        steppedUs_ += waitUs_;
        beforeStepUs_ = intervalUs_;
        setInterval(uint64_t{intervalUs_} * 9 / 10);
    }
}

void ViewerPace::onFrameSent(uint64_t orderedUs, uint64_t capturedUs) noexcept {
    // An order can stand long before the picture changes. One interval of that is the
    // display's own step, which must not add up; the rest is a frame that came late.
    const uint64_t late = capturedUs > streamUs_ ? capturedUs - streamUs_ : 0;
    lastOrderUs_ = std::max(orderedUs, late);
}

std::optional<uint64_t> ViewerPace::notBeforeUs(uint64_t nowUs) noexcept {
    stepCloser(nowUs);
    if (intervalUs_ == streamUs_) return std::nullopt;
    return lastOrderUs_ + intervalUs_;
}

} // namespace satellite::screen
