// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/hex.h"

#include <sodium.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::net {

inline std::array<uint8_t, crypto_hash_sha256_BYTES>
sha256Chunks(std::span<const std::string_view> chunks) noexcept {
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    for (const std::string_view c : chunks) {
        if (!c.empty()) {
            crypto_hash_sha256_update(&st, reinterpret_cast<const unsigned char*>(c.data()),
                                      c.size());
        }
    }
    std::array<uint8_t, crypto_hash_sha256_BYTES> out{};
    crypto_hash_sha256_final(&st, out.data());
    return out;
}

inline std::array<uint8_t, crypto_hash_sha256_BYTES>
sha256Bytes(std::span<const uint8_t> data) noexcept {
    std::array<uint8_t, crypto_hash_sha256_BYTES> out{};
    crypto_hash_sha256(out.data(), data.data(), data.size());
    return out;
}

inline std::string sha256Hex(std::string_view input) {
    const auto digest = sha256Bytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(input.data()), input.size()));
    return hexEncode(digest.data(), digest.size());
}

inline bool sha256OfFile(const std::filesystem::path& path, std::string& hexOut, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        err = "Cannot open file for hashing";
        return false;
    }
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    std::vector<char> buf(size_t{64} * 1024);
    while (f.read(buf.data(), static_cast<std::streamsize>(buf.size())) || f.gcount() > 0) {
        const std::streamsize n = f.gcount();
        if (n <= 0) break;
        crypto_hash_sha256_update(&st, reinterpret_cast<const unsigned char*>(buf.data()),
                                  static_cast<size_t>(n));
    }
    if (f.bad()) {
        err = "Cannot read file for hashing";
        return false;
    }
    std::array<uint8_t, crypto_hash_sha256_BYTES> digest{};
    crypto_hash_sha256_final(&st, digest.data());
    hexOut = hexEncode(digest.data(), digest.size());
    return true;
}

} // namespace satellite::net
