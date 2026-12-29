// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <sodium.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite {

inline std::string base64Encode(std::span<const uint8_t> data) {
    const size_t cap = sodium_base64_encoded_len(data.size(), sodium_base64_VARIANT_ORIGINAL);
    std::string out(cap, '\0');
    sodium_bin2base64(out.data(), out.size(), data.data(), data.size(),
                      sodium_base64_VARIANT_ORIGINAL);
    out.resize(cap > 0U ? cap - 1U : 0U);
    return out;
}

inline std::vector<uint8_t> base64Decode(std::string_view encoded) {
    if (encoded.empty()) return {};
    std::vector<uint8_t> out((encoded.size() / 4U) * 3U + 3U);
    size_t binLen = 0U;
    const char* end = nullptr;
    if (sodium_base642bin(out.data(), out.size(), encoded.data(), encoded.size(), "\r\n", &binLen,
                          &end, sodium_base64_VARIANT_ORIGINAL) != 0 ||
        end != encoded.data() + encoded.size()) {
        return {};
    }
    out.resize(binLen);
    return out;
}

inline std::string encodeBase64DataUrl(std::string_view mimeType, std::string_view bytes,
                                       size_t maxTotalBytes) {
    if (mimeType.empty() || bytes.empty()) return {};
    const size_t prefixLen = 5U + mimeType.size() + 8U;
    const size_t b64Len =
        sodium_base64_encoded_len(bytes.size(), sodium_base64_VARIANT_ORIGINAL) - 1U;
    if (prefixLen + b64Len > maxTotalBytes) return {};
    std::string out;
    out.reserve(prefixLen + b64Len);
    out.append("data:").append(mimeType).append(";base64,");
    out.append(base64Encode(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size())));
    return out;
}

} // namespace satellite
