// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <string_view>

namespace satellite {

// RFC 9110 If-None-Match comparison: comma-delimited list respecting quoted
// entity-tags, weak `W/` prefix, and wildcard `*`.
inline bool ifNoneMatchMatches(std::string_view header, std::string_view etag) noexcept {
    if (header.empty() || etag.empty()) return false;
    size_t pos = 0;
    while (pos < header.size()) {
        bool inQuotes = false;
        size_t end = pos;
        while (end < header.size()) {
            const char c = header[end];
            if (c == '"') {
                inQuotes = !inQuotes;
            } else if (c == ',' && !inQuotes) {
                break;
            }
            ++end;
        }
        std::string_view tag = header;
        tag.remove_prefix(pos);
        tag.remove_suffix(header.size() - end);
        pos = (end < header.size()) ? (end + 1U) : header.size();
        while (!tag.empty() && (tag.front() == ' ' || tag.front() == '\t')) tag.remove_prefix(1U);
        while (!tag.empty() && (tag.back() == ' ' || tag.back() == '\t')) tag.remove_suffix(1U);
        if (tag.empty()) continue;
        if (tag == "*") return true;
        if (tag.starts_with("W/")) tag.remove_prefix(2U);
        if (tag == etag) return true;
    }
    return false;
}

} // namespace satellite
