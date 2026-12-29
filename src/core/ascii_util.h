// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cctype>
#include <string>
#include <string_view>

namespace satellite {

inline constexpr char asciiLowerChar(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline std::string asciiToLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = asciiLowerChar(c);
    return out;
}

inline bool asciiEqualCi(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLowerChar(a[i]) != asciiLowerChar(b[i])) return false;
    }
    return true;
}

inline bool asciiStartsWithCi(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (asciiLowerChar(text[i]) != asciiLowerChar(prefix[i])) return false;
    }
    return true;
}

inline bool asciiContainsCi(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (asciiLowerChar(haystack[i + j]) != asciiLowerChar(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

inline std::string_view asciiTrim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
        s.remove_prefix(1U);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
        s.remove_suffix(1U);
    }
    return s;
}

} // namespace satellite
