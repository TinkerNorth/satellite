// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure ASCII, date, and offline-path helpers shared across the launcher parsers.
#pragma once

#include "core/screen/steam_vdf.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::screen::parsers {

inline constexpr char asciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool eqCi(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLower(a[i]) != asciiLower(b[i])) return false;
    }
    return true;
}

inline bool startsWithCi(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    text.remove_suffix(text.size() - prefix.size());
    return eqCi(text, prefix);
}

inline bool containsCi(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        std::string_view slice = haystack;
        slice.remove_prefix(i);
        slice.remove_suffix(slice.size() - needle.size());
        if (eqCi(slice, needle)) return true;
    }
    return false;
}

inline std::string_view trimSv(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
        s.remove_prefix(1U);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
        s.remove_suffix(1U);
    }
    return s;
}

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

// Pure Howard Hinnant civil-calendar math (zero <ctime>/gmtime dependencies).
inline int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) noexcept {
    y -= (m <= 2U) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned shiftedM = m > 2U ? (m - 3U) : (m + 9U);
    const unsigned doy = (153U * shiftedM + 2U) / 5U + d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

inline uint16_t utcYearFromEpochSeconds(int64_t epochSec) noexcept {
    int64_t z = epochSec >= 0 ? (epochSec / 86400) : ((epochSec - 86399) / 86400);
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    const unsigned mp = (5U * doy + 2U) / 153U;
    const unsigned m = mp < 10U ? (mp + 3U) : (mp - 9U);
    y += (m <= 2U) ? 1 : 0;
    if (y < 1970 || y > 2100) return 0;
    return static_cast<uint16_t>(y);
}

inline uint16_t extractLeadingYear(std::string_view text) noexcept {
    text = trimSv(text);
    if (text.size() < 4U) return 0;
    const auto parsed = parseU64(text.substr(0, 4U));
    if (!parsed || *parsed < 1970U || *parsed > 2100U) return 0;
    return static_cast<uint16_t>(*parsed);
}

inline uint64_t parseIso8601UtcEpochSeconds(std::string_view text) noexcept {
    text = trimSv(text);
    if (text.empty()) return 0;
    if (const auto rawNum = parseU64(text)) {
        return (*rawNum > 100'000'000'000ULL) ? (*rawNum / 1000ULL) : *rawNum;
    }
    if (text.size() < 10U || text[4] != '-' || text[7] != '-') return 0;
    const auto year = parseU64(text.substr(0, 4U));
    const auto month = parseU64(text.substr(5U, 2U));
    const auto day = parseU64(text.substr(8U, 2U));
    if (!year || !month || !day || *year < 1970U || *year > 2100U || *month < 1U || *month > 12U ||
        *day < 1U || *day > 31U) {
        return 0;
    }
    uint64_t hour = 0;
    uint64_t minute = 0;
    uint64_t second = 0;
    if (text.size() >= 19U && (text[10] == 'T' || text[10] == 't' || text[10] == ' ') &&
        text[13] == ':' && text[16] == ':') {
        const auto h = parseU64(text.substr(11U, 2U));
        const auto m = parseU64(text.substr(14U, 2U));
        const auto s = parseU64(text.substr(17U, 2U));
        if (h && m && s && *h < 24U && *m < 60U && *s <= 60U) {
            hour = *h;
            minute = *m;
            second = *s;
        }
    }
    const int64_t days = daysFromCivil(static_cast<int64_t>(*year), static_cast<unsigned>(*month),
                                       static_cast<unsigned>(*day));
    if (days < 0) return 0;
    return static_cast<uint64_t>(days) * 86400ULL + hour * 3600ULL + minute * 60ULL + second;
}

inline bool hasPathTraversalToken(std::string_view path) noexcept {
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
