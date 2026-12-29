// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace satellite {

inline constexpr std::array<uint32_t, 256> kCrc32IeeeTable = []() constexpr noexcept {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256U; ++i) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            c = (c & 1U) != 0U ? (0xEDB88320U ^ (c >> 1U)) : (c >> 1U);
        }
        table[i] = c;
    }
    return table;
}();

inline uint32_t crc32Ieee(std::span<const uint8_t> data) noexcept {
    uint32_t crc = 0xFFFFFFFFU;
    for (const uint8_t byte : data) {
        crc = kCrc32IeeeTable[(crc ^ static_cast<uint32_t>(byte)) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

inline uint32_t crc32Ieee(std::string_view data) noexcept {
    return crc32Ieee(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
}

} // namespace satellite
