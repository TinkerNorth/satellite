// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <optional>
#include <string>

namespace satellite::test {

// What an environment variable says; nothing when it is not set or empty, which Windows
// does not tell apart.
inline std::optional<std::string> environmentValue(const char* name) {
#ifdef _MSC_VER
    // MSVC calls std::getenv unsafe, and its lane builds with warnings as errors.
    char* raw = nullptr;
    size_t size = 0;
    if (_dupenv_s(&raw, &size, name) != 0 || raw == nullptr) return std::nullopt;
    std::string value(raw);
    std::free(raw);
#else
    const char* const raw = std::getenv(name);
    if (raw == nullptr) return std::nullopt;
    std::string value(raw);
#endif
    if (value.empty()) return std::nullopt;
    return value;
}

} // namespace satellite::test
