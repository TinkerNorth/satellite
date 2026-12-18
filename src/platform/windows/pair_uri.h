// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace satellite::win {

enum class PairUriAction : uint8_t {
    Invalid,
    Open,         // satellite-pair:open or satellite-pair:open/<deviceId>
    OpenSettings, // satellite-pair:settings
    Accept,       // satellite-pair:accept/<deviceId>
    Decline,      // satellite-pair:decline/<deviceId> or satellite-pair:reject/<deviceId>
};

struct ParsedPairUri {
    PairUriAction action = PairUriAction::Invalid;
    std::string deviceId;
};

inline std::string_view trimTrailingUriNoise(std::string_view value) {
    while (!value.empty() && (value.back() == '/' || value.back() == ' ' || value.back() == '\r' ||
                              value.back() == '\n' || value.back() == '"')) {
        value.remove_suffix(1);
    }
    return value;
}

inline ParsedPairUri parsePairProtocolUri(std::string_view uri) {
    constexpr std::string_view kScheme = "satellite-pair:";
    if (uri.size() < kScheme.size() || uri.substr(0, kScheme.size()) != kScheme) { return {}; }
    std::string_view rest = trimTrailingUriNoise(uri.substr(kScheme.size()));
    while (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);
    if (rest.empty()) return {};

    const size_t slash = rest.find('/');
    const std::string_view verb = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    const std::string_view tail = (slash == std::string_view::npos)
                                      ? std::string_view{}
                                      : trimTrailingUriNoise(rest.substr(slash + 1));

    if (verb == "open") { return {PairUriAction::Open, std::string(tail)}; }
    if (verb == "settings") { return {PairUriAction::OpenSettings, {}}; }
    if (tail.empty()) return {};
    if (verb == "accept") { return {PairUriAction::Accept, std::string(tail)}; }
    if (verb == "decline" || verb == "reject") {
        return {PairUriAction::Decline, std::string(tail)};
    }
    return {};
}

} // namespace satellite::win
