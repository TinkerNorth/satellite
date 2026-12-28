// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/viewer_pace.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint32_t US_PER_DECODE_UNIT = 10;

} // namespace

void ViewerPace::setPacingMode(PacingMode mode) noexcept {
    pacingMode_ = mode;
    if (mode == PacingMode::LowestLatency && waitUs_ > FIRST_WAIT_US / 2 && !slowed_) {
        waitUs_ = FIRST_WAIT_US / 2;
    } else if (mode != PacingMode::LowestLatency && waitUs_ < FIRST_WAIT_US) {
        waitUs_ = FIRST_WAIT_US;
    }
}

void ViewerPace::turnBehind(uint64_t nowUs) noexcept {
    if (triedUs_ && nowUs - *triedUs_ < KEPT_US) waitUs_ = std::min(waitUs_ * 2, LONGEST_WAIT_US);
    triedUs_.reset();
    decodeUs_ = 0;
}

void ViewerPace::turnInTime(uint64_t nowUs) noexcept {
    inTimeUs_ = nowUs;
    if (decodeUs_ != 0) {
        uint32_t margin = decodeUs_ / 10;
        if (pacingMode_ == PacingMode::LowestLatency) {
            margin = decodeUs_ / 20;
        } else if (pacingMode_ == PacingMode::Smooth) {
            margin = decodeUs_ / 5;
        }
        intervalUs_ = std::max(streamUs_, decodeUs_ + margin);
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
        waitUs_ = pacingMode_ == PacingMode::LowestLatency ? FIRST_WAIT_US / 2 : FIRST_WAIT_US;
        slowed_ = false;
    }
}

void ViewerPace::onReport(bool behind, uint16_t decode10us, uint64_t nowUs) noexcept {
    passTime(nowUs);
    const bool turned = behind != behind_;
    behind_ = behind;
    if (turned && behind) turnBehind(nowUs);
    if ((turned || behind) && decode10us != 0) decodeUs_ = decode10us * US_PER_DECODE_UNIT;
    if (turned && !behind) turnInTime(nowUs);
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
