// SPDX-License-Identifier: LGPL-3.0-or-later

// The steps of the operator's check, by the names the dashboard has words for.
#pragma once

#include "core/screen/picture_port.h"

#include <cstdint>

namespace satellite::screen {

// The steps, in their order.
enum class CheckStep : uint8_t { None, Capture, Encode, Sound, Send };

constexpr const char* checkStepName(CheckStep step) noexcept {
    switch (step) {
    case CheckStep::None:
        break;
    case CheckStep::Capture:
        return "capture";
    case CheckStep::Encode:
        return "encode";
    case CheckStep::Sound:
        return "sound";
    case CheckStep::Send:
        return "send";
    }
    return "";
}

constexpr CheckStep stepOf(PictureStage stage) noexcept {
    return stage == PictureStage::Capture ? CheckStep::Capture : CheckStep::Encode;
}

// Where a PC that says beforehand why it cannot would have failed.
constexpr CheckStep stepOf(PictureReason reason) noexcept {
    switch (reason) {
    case PictureReason::NoEncoder:
    case PictureReason::GraphicsFailed:
        return CheckStep::Encode;
    case PictureReason::None:
    case PictureReason::NotOnThisSystem:
    case PictureReason::NoDisplay:
    case PictureReason::NotPermitted:
        break;
    }
    return CheckStep::Capture;
}

} // namespace satellite::screen
