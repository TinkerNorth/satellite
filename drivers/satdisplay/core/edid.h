// SPDX-License-Identifier: MIT
// EDID 1.4 for SatelliteDisplay virtual monitors: a base block and a CTA-861 extension.
// When hdr10 == false, emits the byte-identical SDR EDID; when hdr10 == true, appends
// CTA-861 BT.2020 Colorimetry + HDR Static Metadata (SMPTE ST 2084 PQ) blocks.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satdisplay {

inline constexpr std::size_t EDID_BLOCK_BYTES = 128;
inline constexpr std::size_t EDID_BYTES = 2 * EDID_BLOCK_BYTES;
inline constexpr std::size_t EDID_NAME_CHARS = 12;

using Edid = std::array<std::uint8_t, EDID_BYTES>;

struct EdidIdentity {
    std::array<char, 3> vendor{};
    std::uint16_t productCode{};
    std::uint32_t serialNumber{};

    friend bool operator==(const EdidIdentity&, const EdidIdentity&) = default;
};

struct EdidOptions {
    EdidIdentity identity;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t refreshMillihertz{};
    std::uint32_t widthMillimetres{};
    std::uint32_t heightMillimetres{};
    std::string_view name;
    bool hdr10{false};
};

struct DetailedTiming {
    std::uint32_t pixelClock10kHz{};
    std::uint16_t horizontalActive{};
    std::uint16_t horizontalBlanking{};
    std::uint16_t verticalActive{};
    std::uint16_t verticalBlanking{};

    friend bool operator==(const DetailedTiming&, const DetailedTiming&) = default;
};

Edid buildEdid(const EdidOptions& options);

bool checksumsHold(const Edid& edid);

std::optional<EdidIdentity> readIdentity(const Edid& edid);

std::optional<std::string> readName(const Edid& edid);

DetailedTiming readPreferredTiming(const Edid& edid);

} // namespace satdisplay
