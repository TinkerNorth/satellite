// SPDX-License-Identifier: MIT
#include "core/identity.h"

namespace satdisplay {

namespace {

constexpr std::uint16_t PRODUCT_CODE_BASE = 0x5000;
constexpr std::uint64_t PRODUCT_CODE_BITS = 0xfff;
constexpr unsigned HALF_BITS = 32;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned WORD_BITS = 16;
constexpr std::uint32_t CONTAINER_FIRST = 0x89490b8bU;
constexpr std::array<std::uint8_t, 2> CONTAINER_MARK{0x8f, 0xd3};
constexpr std::array<std::uint8_t, 2> CONTAINER_TAIL{'T', 'N'};

std::uint8_t byteAt(const std::uint64_t value, const unsigned index) {
    return static_cast<std::uint8_t>((value >> (BYTE_BITS * index)) & 0xffU);
}

std::uint16_t wordAt(const std::uint64_t value, const unsigned index) {
    return static_cast<std::uint16_t>((value >> (WORD_BITS * index)) & 0xffffU);
}

} // namespace

std::uint16_t productCodeOf(const std::uint64_t displayId) {
    return static_cast<std::uint16_t>(PRODUCT_CODE_BASE | (displayId & PRODUCT_CODE_BITS));
}

std::uint32_t serialNumberOf(const std::uint64_t displayId) {
    const auto folded =
        static_cast<std::uint32_t>(displayId) ^ static_cast<std::uint32_t>(displayId >> HALF_BITS);
    return folded == 0 ? 1 : folded;
}

Guid containerIdOf(const std::uint64_t displayId) {
    return Guid{CONTAINER_FIRST,
                wordAt(displayId, 3),
                wordAt(displayId, 2),
                {CONTAINER_MARK[0], CONTAINER_MARK[1], byteAt(displayId, 3), byteAt(displayId, 2),
                 byteAt(displayId, 1), byteAt(displayId, 0), CONTAINER_TAIL[0], CONTAINER_TAIL[1]}};
}

EdidIdentity edidIdentityOf(const std::uint64_t displayId) {
    return EdidIdentity{VENDOR, productCodeOf(displayId), serialNumberOf(displayId)};
}

} // namespace satdisplay
