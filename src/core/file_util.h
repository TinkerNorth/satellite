// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace satellite {

// configPath() and every path made from it as text are UTF-8 on every system. A path made of such a
// text as it is has other letters on Windows, which reads it in the code page of the process.
inline std::filesystem::path pathFromUtf8(std::string_view utf8) {
    return std::u8string(utf8.begin(), utf8.end());
}

// For what takes a file by its UTF-8 name on every system, as OpenSSL does.
inline std::string utf8FromPath(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

inline bool readFileBytes(const std::filesystem::path& path, std::string& out,
                          size_t maxBytes = 0U) {
    out.clear();
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const std::streampos endPos = in.tellg();
    if (endPos < 0) return false;
    const auto size = static_cast<size_t>(endPos);
    if (maxBytes > 0U && size > maxBytes) return false;
    in.seekg(0, std::ios::beg);
    out.resize(size);
    if (size > 0U && !in.read(out.data(), static_cast<std::streamsize>(size))) {
        out.clear();
        return false;
    }
    return true;
}

inline std::string readFileString(const std::filesystem::path& path, size_t maxBytes = 0U) {
    std::string out;
    (void)readFileBytes(path, out, maxBytes);
    return out;
}

} // namespace satellite
