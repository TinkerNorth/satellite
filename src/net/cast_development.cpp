// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_development.h"

#include <cstdlib>
#include <fstream>
#include <iterator>

namespace satellite::cast {

namespace {

std::string variableOfThisRun(const char* name) {
#ifdef _MSC_VER
    char* raw = nullptr;
    size_t size = 0;
    if (_dupenv_s(&raw, &size, name) != 0 || raw == nullptr) return {};
    std::string value(raw);
    std::free(raw);
    return value;
#else
    const char* const raw = std::getenv(name);
    return raw == nullptr ? std::string() : std::string(raw);
#endif
}

std::string wholeFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

CastDevelopment castDevelopment(std::string_view version,
                                const std::function<std::string(const char*)>& variable,
                                const std::function<std::string(const std::string&)>& file) {
    if (!version.ends_with("-dev")) return {};
    CastDevelopment out;
    out.onThisPc = true;
    out.nowhereElse = variable("SATELLITE_CAST_SEARCH") == "loopback";
    const std::string root = variable("SATELLITE_CAST_DEV_ROOT");
    if (!root.empty()) out.extraRoot = file(root);
    return out;
}

CastDevelopment castDevelopment(std::string_view version) {
    return castDevelopment(version, variableOfThisRun, wholeFile);
}

} // namespace satellite::cast
