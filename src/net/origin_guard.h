// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>

namespace satellite {

inline bool isLoopbackLiteral(std::string_view h) {
    return h == "127.0.0.1" || h == "localhost" || h == "::1";
}

inline bool isValidPort(std::string_view port) {
    if (port.empty() || port.front() < '0' || port.front() > '9') return false;
    uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(port.data(), port.data() + port.size(), value);
    return ec == std::errc{} && ptr == port.data() + port.size() && value >= 1U && value <= 65535U;
}

inline bool isLoopbackHost(std::string_view v) {
    if (v.empty()) return false;
    if (v.front() == '[') {
        const size_t close = v.find(']');
        if (close == std::string_view::npos) return false;
        const std::string_view host = v.substr(1, close - 1);
        if (host != "::1") return false;
        const std::string_view rest = v.substr(close + 1);
        if (rest.empty()) return true;
        return rest.front() == ':' && isValidPort(rest.substr(1));
    }
    if (isLoopbackLiteral(v)) return true;
    const size_t colon = v.find(':');
    if (colon == std::string_view::npos || v.find(':', colon + 1) != std::string_view::npos) {
        return false;
    }
    return isLoopbackLiteral(v.substr(0, colon)) && isValidPort(v.substr(colon + 1));
}

inline bool isLoopbackOrigin(std::string_view origin) {
    auto asciiEq = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + 32) : a[i];
            if (ca != b[i]) return false;
        }
        return true;
    };
    size_t hostOffset = 0;
    if (origin.size() > 7 && asciiEq(origin.substr(0, 7), "http://")) {
        hostOffset = 7;
    } else if (origin.size() > 8 && asciiEq(origin.substr(0, 8), "https://")) {
        hostOffset = 8;
    } else {
        return false;
    }
    return isLoopbackHost(origin.substr(hostOffset));
}

} // namespace satellite
