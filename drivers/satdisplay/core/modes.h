// SPDX-License-Identifier: MIT
#pragma once

#include "core/screen/satdisplay_protocol.h"

#include <cstdint>

namespace satdisplay {

struct Rational {
    std::uint32_t numerator{};
    std::uint32_t denominator{};

    friend bool operator==(const Rational&, const Rational&) = default;
};

struct SignalTiming {
    std::uint64_t pixelRate{};
    std::uint32_t width{};
    std::uint32_t height{};
    Rational verticalRate;
    Rational horizontalRate;

    friend bool operator==(const SignalTiming&, const SignalTiming&) = default;
};

SignalTiming signalTimingOf(const WireMode& mode);

} // namespace satdisplay
