// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <string>

namespace satellite {

// The base directory an XDG Base Directory variable names, or `fallback` when
// the variable is unset, empty or relative. The specification (0.8): "All
// paths set in these environment variables must be absolute. If an
// implementation encounters a relative path in any of these variables it
// should consider the path invalid and ignore it."
inline std::string xdgBaseDir(const char* value, const std::string& fallback) {
    const bool absolute = value != nullptr && value[0] == '/';
    return absolute ? std::string(value) : fallback;
}

} // namespace satellite
