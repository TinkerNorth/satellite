// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure FIPS 180-4 SHA-256 helper (zero external/OS dependencies).
#pragma once

#include <string>
#include <string_view>

namespace satellite {

std::string sha256HexLower(std::string_view input);

} // namespace satellite
