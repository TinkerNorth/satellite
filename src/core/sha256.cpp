// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/sha256.h"

#include "core/hex.h"
#include "core/sha256_provider.h"

#include <array>

namespace satellite {

std::string sha256HexLower(std::string_view input) {
    const Sha256ChunksFn fn = sha256Provider();
    if (fn == nullptr) return {};
    const std::array<std::string_view, 1> chunks = {input};
    const std::array<uint8_t, 32> digest = fn(std::span<const std::string_view>(chunks));
    return hexEncode(digest.data(), digest.size());
}

} // namespace satellite
