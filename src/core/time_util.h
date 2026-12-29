// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace satellite {

struct UtcDate {
    int year = 1970;
    unsigned month = 1;
    unsigned day = 1;
};

inline std::optional<int64_t> civilDaysFromUtc(int year, unsigned month, unsigned day) noexcept {
    const std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{month},
                                          std::chrono::day{day}};
    if (!ymd.ok()) return std::nullopt;
    return std::chrono::sys_days{ymd}.time_since_epoch().count();
}

inline UtcDate utcDateFromDays(int64_t days) noexcept {
    const std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::days{days}}};
    return {static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
            static_cast<unsigned>(ymd.day())};
}

inline std::optional<int64_t> parseIso8601UtcEpoch(std::string_view text,
                                                   bool requireTime = false) noexcept {
    auto parseFixed = [](std::string_view s, unsigned& out) noexcept {
        if (s.empty() || s.front() < '0' || s.front() > '9') return false;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
        return ec == std::errc{} && ptr == s.data() + s.size();
    };
    if (text.size() < 10U || text[4] != '-' || text[7] != '-') return std::nullopt;
    unsigned y = 0, mo = 0, d = 0;
    if (!parseFixed(text.substr(0, 4), y) || !parseFixed(text.substr(5, 2), mo) ||
        !parseFixed(text.substr(8, 2), d)) {
        return std::nullopt;
    }
    const auto days = civilDaysFromUtc(static_cast<int>(y), mo, d);
    if (!days) return std::nullopt;
    unsigned h = 0, mi = 0, se = 0;
    const bool hasTime = text.size() >= 19U &&
                         (text[10] == 'T' || text[10] == 't' || text[10] == ' ') &&
                         text[13] == ':' && text[16] == ':';
    if (requireTime && (!hasTime || text[10] != 'T')) return std::nullopt;
    if (hasTime) {
        if (!parseFixed(text.substr(11, 2), h) || !parseFixed(text.substr(14, 2), mi) ||
            !parseFixed(text.substr(17, 2), se) || h >= 24U || mi >= 60U || se > 60U) {
            if (requireTime) return std::nullopt;
            h = mi = se = 0;
        }
    }
    return *days * 86400LL + static_cast<int64_t>(h) * 3600LL + static_cast<int64_t>(mi) * 60LL +
           static_cast<int64_t>(se);
}

} // namespace satellite
