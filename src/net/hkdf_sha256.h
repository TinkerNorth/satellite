// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <sodium.h>

#include <array>
#include <cstdint>
#include <span>

namespace satellite::net {

using HmacSha256Mac = std::array<uint8_t, crypto_auth_hmacsha256_BYTES>;

inline HmacSha256Mac hmacSha256(std::span<const uint8_t> key,
                                std::span<const uint8_t> message) noexcept {
    HmacSha256Mac out{};
    crypto_auth_hmacsha256_state st;
    crypto_auth_hmacsha256_init(&st, key.data(), key.size());
    crypto_auth_hmacsha256_update(&st, message.data(), message.size());
    crypto_auth_hmacsha256_final(&st, out.data());
    sodium_memzero(&st, sizeof(st));
    return out;
}

// RFC 5869 HKDF-SHA256 single 32-byte block: PRK = HMAC(salt, ikm); OKM = HMAC(PRK, info || 0x01).
inline HmacSha256Mac hkdfSha256SingleBlock(std::span<const uint8_t> salt,
                                           std::span<const uint8_t> ikm,
                                           std::span<const uint8_t> info) noexcept {
    HmacSha256Mac prk = hmacSha256(salt, ikm);
    HmacSha256Mac okm{};
    crypto_auth_hmacsha256_state st;
    crypto_auth_hmacsha256_init(&st, prk.data(), prk.size());
    crypto_auth_hmacsha256_update(&st, info.data(), info.size());
    const uint8_t counter = 0x01U;
    crypto_auth_hmacsha256_update(&st, &counter, 1U);
    crypto_auth_hmacsha256_final(&st, okm.data());
    sodium_memzero(&st, sizeof(st));
    sodium_memzero(prk.data(), prk.size());
    return okm;
}

} // namespace satellite::net
