// SPDX-License-Identifier: LGPL-3.0-or-later
#include "session_crypto.h"
#include "core/bits.h"
#include "net/hkdf_sha256.h"

#include <sodium.h>

#include <array>
#include <cstring>
#include <span>

namespace bits = satellite::bits;

void fillRandomBytes(uint8_t* dst, size_t len) noexcept {
    if (dst != nullptr && len > 0U) randombytes_buf(dst, len);
}

void deriveSessionKeyEx(const uint8_t pairingKey[CRYPTO_KEY_SIZE], const uint8_t* sessionSalt,
                        size_t saltLen, uint32_t token, uint8_t outSessionKey[CRYPTO_KEY_SIZE]) {
    static constexpr char INFO_LABEL[] = "satellite-session-v1";
    std::array<uint8_t, sizeof(INFO_LABEL) - 1 + 4> info{};
    std::memcpy(info.data(), INFO_LABEL, sizeof(INFO_LABEL) - 1);
    bits::storeBe32(info.data() + sizeof(INFO_LABEL) - 1, token);

    auto okm = satellite::net::hkdfSha256SingleBlock({sessionSalt, saltLen},
                                                     {pairingKey, CRYPTO_KEY_SIZE}, info);
    static_assert(okm.size() == CRYPTO_KEY_SIZE, "one HKDF block fills the session key");
    std::memcpy(outSessionKey, okm.data(), CRYPTO_KEY_SIZE);
    sodium_memzero(okm.data(), okm.size());
}

void deriveSessionKey(const uint8_t pairingKey[CRYPTO_KEY_SIZE],
                      const uint8_t sessionSalt[SESSION_SALT_SIZE], uint32_t token,
                      uint8_t outSessionKey[CRYPTO_KEY_SIZE]) {
    deriveSessionKeyEx(pairingKey, sessionSalt, SESSION_SALT_SIZE, token, outSessionKey);
}

std::string computeHmacProof(const uint8_t pairingKey[CRYPTO_KEY_SIZE],
                             const std::string& deviceId) {
    const std::string msg = "satellite-proof:" + deviceId;
    auto mac = satellite::net::hmacSha256(
        {pairingKey, CRYPTO_KEY_SIZE}, {reinterpret_cast<const uint8_t*>(msg.data()), msg.size()});
    char hex[crypto_auth_hmacsha256_BYTES * 2 + 1];
    sodium_bin2hex(hex, sizeof(hex), mac.data(), mac.size());
    sodium_memzero(mac.data(), mac.size());
    return {hex};
}

bool verifyHmacProof(const uint8_t pairingKey[CRYPTO_KEY_SIZE], const std::string& deviceId,
                     const std::string& proofHex) {
    if (proofHex.size() != size_t{crypto_auth_hmacsha256_BYTES} * 2) return false;
    uint8_t supplied[crypto_auth_hmacsha256_BYTES];
    size_t binLen = 0;
    const char* hexEnd = nullptr;
    if (sodium_hex2bin(supplied, sizeof(supplied), proofHex.data(), proofHex.size(), nullptr,
                       &binLen, &hexEnd) != 0 ||
        binLen != sizeof(supplied) || hexEnd != proofHex.data() + proofHex.size()) {
        sodium_memzero(supplied, sizeof(supplied));
        return false;
    }
    const std::string msg = "satellite-proof:" + deviceId;
    auto expected = satellite::net::hmacSha256(
        {pairingKey, CRYPTO_KEY_SIZE}, {reinterpret_cast<const uint8_t*>(msg.data()), msg.size()});
    const bool ok = sodium_memcmp(supplied, expected.data(), expected.size()) == 0;
    sodium_memzero(supplied, sizeof(supplied));
    sodium_memzero(expected.data(), expected.size());
    return ok;
}

namespace {

void buildNonceAndAad(uint8_t direction, uint32_t counter, uint32_t token,
                      uint8_t nonce[CRYPTO_NONCE_SIZE], uint8_t aad[4]) {
    std::memset(nonce, 0, CRYPTO_NONCE_SIZE);
    nonce[0] = direction;
    nonce[8] = (uint8_t)(counter >> 24U);
    nonce[9] = (uint8_t)(counter >> 16U);
    nonce[10] = (uint8_t)(counter >> 8U);
    nonce[11] = (uint8_t)(counter);
    aad[0] = (uint8_t)(token >> 24U);
    aad[1] = (uint8_t)(token >> 16U);
    aad[2] = (uint8_t)(token >> 8U);
    aad[3] = (uint8_t)(token);
}

} // namespace

bool encryptPacket(const uint8_t key[CRYPTO_KEY_SIZE], uint8_t direction, uint32_t counter,
                   uint32_t token, const uint8_t* plaintext, size_t ptLen, uint8_t* ciphertext,
                   unsigned long long* ctLen) {
    uint8_t nonce[CRYPTO_NONCE_SIZE];
    uint8_t aad[4];
    buildNonceAndAad(direction, counter, token, nonce, aad);
    return crypto_aead_chacha20poly1305_ietf_encrypt(ciphertext, ctLen, plaintext, ptLen, aad,
                                                     sizeof(aad), nullptr, nonce, key) == 0;
}

bool decryptPacket(const uint8_t key[CRYPTO_KEY_SIZE], uint8_t direction, uint32_t counter,
                   uint32_t token, const uint8_t* ciphertext, size_t ctLen, uint8_t* plaintext,
                   unsigned long long* ptLen) {
    uint8_t nonce[CRYPTO_NONCE_SIZE];
    uint8_t aad[4];
    buildNonceAndAad(direction, counter, token, nonce, aad);
    return crypto_aead_chacha20poly1305_ietf_decrypt(plaintext, ptLen, nullptr, ciphertext, ctLen,
                                                     aad, sizeof(aad), nonce, key) == 0;
}
