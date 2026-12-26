// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/win_vpl_lookup.h"

#include <charconv>
#include <cstddef>
#include <system_error>

namespace satellite::screen {

namespace {

constexpr uint32_t INTEL_PCI_VENDOR = 0x8086U;

char asciiLower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
    return c;
}

bool asciiAlpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

std::string normalizeWindowsPathLower(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char c : input) { out.push_back(c == '/' ? '\\' : asciiLower(c)); }
    while (out.size() > 3U && out.back() == '\\') out.pop_back();
    return out;
}

bool containsTraversalOrEmptySegment(std::string_view normalized) {
    // Expects normalized path starting with "<drive>:\"
    if (normalized.size() < 3U || !asciiAlpha(normalized[0]) || normalized[1] != ':' ||
        normalized[2] != '\\') {
        return true;
    }
    size_t pos = 3U;
    while (pos <= normalized.size()) {
        const size_t next = normalized.find('\\', pos);
        const std::string_view seg = next == std::string_view::npos
                                         ? normalized.substr(pos)
                                         : normalized.substr(pos, next - pos);
        if (seg.empty() || seg == "." || seg == "..") return true;
        if (next == std::string_view::npos) break;
        pos = next + 1U;
    }
    return false;
}

std::optional<uint32_t> findHex4AfterToken(std::string_view lowerText,
                                           std::string_view token) noexcept {
    const size_t pos = lowerText.find(token);
    if (pos == std::string_view::npos) return std::nullopt;
    const size_t start = pos + token.size();
    if (start + 4U > lowerText.size()) return std::nullopt;
    uint32_t value = 0;
    const char* const begin = lowerText.data() + start;
    const char* const end = begin + 4U;
    const auto [ptr, ec] = std::from_chars(begin, end, value, 16);
    if (ec != std::errc{} || ptr != end) return std::nullopt;
    return value;
}

bool hasPathSeparator(std::string_view name) noexcept {
    return name.find('\\') != std::string_view::npos || name.find('/') != std::string_view::npos ||
           name.find("..") != std::string_view::npos;
}

bool isExcludedDispatcherOrSwDll(std::string_view lowerName) noexcept {
    return lowerName == "libvpl.dll" || lowerName == "libvpld.dll" || lowerName == "libmfx.dll" ||
           lowerName == "libvplswref64.dll" || lowerName == "libvplswref32.dll";
}

} // namespace

std::optional<IntelPnpDevice> parseIntelDeviceInstanceId(std::string_view instanceId) {
    if (instanceId.empty()) return std::nullopt;
    std::string lower;
    lower.reserve(instanceId.size());
    for (const char c : instanceId) lower.push_back(asciiLower(c));

    const std::optional<uint32_t> vendor = findHex4AfterToken(lower, "ven_");
    if (!vendor || *vendor != INTEL_PCI_VENDOR) return std::nullopt;
    const std::optional<uint32_t> device = findHex4AfterToken(lower, "dev_");
    if (!device || *device == 0U) return std::nullopt;
    return IntelPnpDevice{*vendor, *device};
}

bool isTrustedIntelDriverDir(std::string_view dir, std::string_view systemRoot) {
    if (dir.empty() || systemRoot.empty()) return false;
    // Reject UNC and extended-length prefixes before normalization.
    if (dir.starts_with("\\\\") || dir.starts_with("//")) return false;

    const std::string normDir = normalizeWindowsPathLower(dir);
    const std::string normRoot = normalizeWindowsPathLower(systemRoot);
    if (containsTraversalOrEmptySegment(normDir) || containsTraversalOrEmptySegment(normRoot)) {
        return false;
    }

    const std::string system32 = normRoot + "\\system32";
    if (normDir == system32) return true;

    const std::string repoPrefix = system32 + "\\driverstore\\filerepository\\";
    return normDir.size() > repoPrefix.size() && normDir.starts_with(repoPrefix);
}

std::optional<std::string> selectIntelRuntimeDll(std::span<const std::string> filenames) {
    const std::string* vplMatch = nullptr;
    const std::string* legacyMatch = nullptr;
    for (const std::string& name : filenames) {
        if (name.empty() || hasPathSeparator(name)) continue;
        std::string lower;
        lower.reserve(name.size());
        for (const char c : name) lower.push_back(asciiLower(c));
        if (!lower.ends_with(".dll") || isExcludedDispatcherOrSwDll(lower)) continue;

        if (lower == "libmfx64-gen.dll") return name;
        if (lower.starts_with("libvpl") && vplMatch == nullptr) vplMatch = &name;
        if (lower == "libmfxhw64.dll" && legacyMatch == nullptr) legacyMatch = &name;
    }
    if (vplMatch != nullptr) return *vplMatch;
    if (legacyMatch != nullptr) return *legacyMatch;
    return std::nullopt;
}

std::string joinWindowsPath(std::string_view dir, std::string_view file) {
    if (dir.empty()) return std::string(file);
    std::string out(dir);
    while (!out.empty() && (out.back() == '\\' || out.back() == '/')) out.pop_back();
    out.push_back('\\');
    out.append(file);
    return out;
}

} // namespace satellite::screen
