// SPDX-License-Identifier: MIT
#pragma once

#include "core/edid.h"
#include "core/screen/satdisplay_protocol.h"

#include <array>
#include <cstdint>

namespace satdisplay {

inline constexpr std::array<char, 3> VENDOR{'T', 'N', 'S'};

std::uint16_t productCodeOf(std::uint64_t displayId);
std::uint32_t serialNumberOf(std::uint64_t displayId);
Guid containerIdOf(std::uint64_t displayId);
EdidIdentity edidIdentityOf(std::uint64_t displayId);

} // namespace satdisplay
