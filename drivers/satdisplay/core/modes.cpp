// SPDX-License-Identifier: MIT
#include "core/modes.h"

#include <numeric>

namespace satdisplay {

namespace {

constexpr std::uint64_t MILLIHERTZ_PER_HERTZ = 1'000;

Rational perThousand(const std::uint64_t thousandths) {
    const std::uint64_t common = std::gcd(thousandths, MILLIHERTZ_PER_HERTZ);
    return {static_cast<std::uint32_t>(thousandths / common),
            static_cast<std::uint32_t>(MILLIHERTZ_PER_HERTZ / common)};
}

} // namespace

SignalTiming signalTimingOf(const WireMode& mode) {
    const std::uint64_t refresh = mode.refreshMillihertz;
    return {std::uint64_t{mode.width} * mode.height * refresh / MILLIHERTZ_PER_HERTZ, mode.width,
            mode.height, perThousand(refresh), perThousand(refresh * mode.height)};
}

} // namespace satdisplay
