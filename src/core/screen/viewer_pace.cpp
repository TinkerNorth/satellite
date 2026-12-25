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

void ViewerPace::turnBehind(uint64_t nowUs) noexcept {
    if (triedUs_ && nowUs - *triedUs_ < KEPT_US) waitUs_ = std::min(waitUs_ * 2, LONGEST_WAIT_US);
    triedUs_.reset();
}

void ViewerPace::turnInTime(uint64_t nowUs) noexcept {
    inTimeUs_ = nowUs;
    if (const std::optional<uint64_t> took = decodeUs(nowUs)) {
        const uint64_t apart = std::min(*took + *took / 10, SLOWEST_US);
        intervalUs_ = std::max(streamUs_, static_cast<uint32_t>(apart));
    }
    if (intervalUs_ > streamUs_) {
        slowed_ = true;
    } else if (slowed_) {
        triedUs_ = nowUs; // nothing says to space them out, so the try goes on from here
    }
}

void ViewerPace::passTime(uint64_t nowUs) noexcept {
    if (behind_) return;
    if (intervalUs_ > streamUs_ && nowUs - inTimeUs_ >= waitUs_) {
        intervalUs_ = streamUs_;
        triedUs_ = nowUs;
    }
    if (triedUs_ && nowUs - *triedUs_ >= KEPT_US) {
        triedUs_.reset();
        waitUs_ = FIRST_WAIT_US;
        slowed_ = false;
    }
}

void ViewerPace::onReport(uint32_t ackFrame, bool behind, uint64_t nowUs) noexcept {
    passTime(nowUs);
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
        turnBehind(nowUs);
    } else {
        turnInTime(nowUs);
    }
}

void ViewerPace::onFrameSent(uint64_t orderedUs, uint64_t capturedUs) noexcept {
    // An order can stand long before the picture changes. One interval of that is the
    // display's own step, which must not add up; the rest is a frame that came late.
    const uint64_t late = capturedUs > streamUs_ ? capturedUs - streamUs_ : 0;
    lastOrderUs_ = std::max(orderedUs, late);
}

std::optional<uint64_t> ViewerPace::notBeforeUs(uint64_t nowUs) noexcept {
    passTime(nowUs);
    if (intervalUs_ == streamUs_) return std::nullopt;
    const uint64_t due = lastOrderUs_ + intervalUs_;
    return behind_ ? due : std::min(due, inTimeUs_ + waitUs_); // when the try is due
}

} // namespace satellite::screen
