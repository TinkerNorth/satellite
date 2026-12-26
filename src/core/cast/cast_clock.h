// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <limits>

namespace satellite::cast {

// Milliseconds on a clock that only goes forward. Nothing here reads one: the time is told.
using TimeMs = int64_t;

inline constexpr TimeMs SECOND = 1000;
inline constexpr TimeMs NEVER = std::numeric_limits<TimeMs>::max();

} // namespace satellite::cast
