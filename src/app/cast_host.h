// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast port of this PC: its networks, its identity, its clock and Google's authorities
// behind adapters/cast/cast_control.h.
#pragma once

#include "core/screen/cast_port.h"

#include <memory>
#include <string_view>

namespace satellite::cast {

// Null where this version has none.
std::unique_ptr<screen::ICastPort> castPort(std::string_view version);

} // namespace satellite::cast
