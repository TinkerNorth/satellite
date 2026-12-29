// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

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
    auto parseFixed = [](std::string_view s, size_t off, size_t len, unsigned& out) noexcept {
        if (len == 0U || off + len > s.size()) return false;
        unsigned v = 0;
        for (size_t i = 0; i < len; ++i) {
            const char c = s[off + i];
            if (c < '0' || c > '9') return false;
            v = v * 10U + static_cast<unsigned>(c - '0');
        }
        out = v;
        return true;
    };
    if (text.size() < 10U || text[4] != '-' || text[7] != '-') return std::nullopt;
    unsigned y = 0, mo = 0, d = 0;
    if (!parseFixed(text, 0U, 4U, y) || !parseFixed(text, 5U, 2U, mo) ||
        !parseFixed(text, 8U, 2U, d)) {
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
        if (!parseFixed(text, 11U, 2U, h) || !parseFixed(text, 14U, 2U, mi) ||
            !parseFixed(text, 17U, 2U, se) || h >= 24U || mi >= 60U || se > 60U) {
            if (requireTime) return std::nullopt;
            h = mi = se = 0;
        }
    }
    return *days * 86400LL + static_cast<int64_t>(h) * 3600LL + static_cast<int64_t>(mi) * 60LL +
           static_cast<int64_t>(se);
}

} // namespace satellite
