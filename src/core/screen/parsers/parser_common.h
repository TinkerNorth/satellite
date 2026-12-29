// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure ASCII, date, and offline-path helpers shared across the launcher parsers.
#pragma once

#include "core/ascii_util.h"
#include "core/screen/steam_vdf.h"
#include "core/time_util.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::screen::parsers {

inline constexpr char asciiLower(char c) noexcept { return satellite::asciiLowerChar(c); }
inline bool eqCi(std::string_view a, std::string_view b) noexcept { return asciiEqualCi(a, b); }
inline bool startsWithCi(std::string_view text, std::string_view prefix) noexcept {
    return asciiStartsWithCi(text, prefix);
}
inline bool containsCi(std::string_view haystack, std::string_view needle) noexcept {
    return asciiContainsCi(haystack, needle);
}
inline std::string_view trimSv(std::string_view s) noexcept { return asciiTrim(s); }

inline std::optional<uint64_t> parseU64(std::string_view s) noexcept {
    s = trimSv(s);
    if (s.empty()) return std::nullopt;
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    return val;
}

inline bool isAllDigits(std::string_view s) noexcept {
    return !s.empty() &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

inline bool isAsciiHex(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline uint16_t utcYearFromEpochSeconds(int64_t epochSec) noexcept {
    const int64_t days = epochSec >= 0 ? (epochSec / 86400) : ((epochSec - 86399) / 86400);
    const UtcDate date = utcDateFromDays(days);
    if (date.year < 1970 || date.year > 2100) return 0;
    return static_cast<uint16_t>(date.year);
}

inline uint16_t extractLeadingYear(std::string_view text) {
    text = trimSv(text);
    if (text.size() < 4U) return 0;
    const auto parsed = parseU64(text.substr(0, 4U));
    if (!parsed || *parsed < 1970U || *parsed > 2100U) return 0;
    return static_cast<uint16_t>(*parsed);
}

inline uint64_t parseIso8601UtcEpochSeconds(std::string_view text) {
    text = trimSv(text);
    if (text.empty()) return 0;
    if (const auto rawNum = parseU64(text)) {
        return (*rawNum > 100'000'000'000ULL) ? (*rawNum / 1000ULL) : *rawNum;
    }
    const auto epoch = parseIso8601UtcEpoch(text, false);
    if (!epoch || *epoch < 0) return 0;
    const uint16_t year = utcYearFromEpochSeconds(*epoch);
    if (year < 1970U || year > 2100U) return 0;
    return static_cast<uint64_t>(*epoch);
}

inline bool hasPathTraversalToken(std::string_view path) {
    size_t pos = 0;
    while (pos <= path.size()) {
        const size_t sep = path.find_first_of("/\\", pos);
        const std::string_view part =
            (sep == std::string_view::npos) ? path.substr(pos) : path.substr(pos, sep - pos);
        if (part == "..") return true;
        if (sep == std::string_view::npos) break;
        pos = sep + 1U;
    }
    return false;
}

inline std::string sanitizeOfflineLocalPath(std::string_view raw) {
    const std::string_view trimmed = trimSv(raw);
    if (trimmed.empty() || isRemoteUrl(trimmed) || hasPathTraversalToken(trimmed)) return {};
    return std::string(trimmed);
}

} // namespace satellite::screen::parsers
