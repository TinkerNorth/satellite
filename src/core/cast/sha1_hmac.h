// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure, allocation-free SHA-1 (RFC 3174) and HMAC-SHA1 (RFC 2104), for STUN
// MESSAGE-INTEGRITY (RFC 5389) and SRTP AES-CM-SHA1-80 (RFC 3711) on hot threads
// that may not allocate.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace satellite::cast {

inline constexpr size_t SHA1_DIGEST_BYTES = 20;
inline constexpr size_t SHA1_BLOCK_BYTES = 64;
using Sha1Digest = std::array<uint8_t, SHA1_DIGEST_BYTES>;

class Sha1 {
  public:
    Sha1() noexcept = default;
    void update(std::span<const uint8_t> data) noexcept;
    Sha1Digest finish() noexcept;

  private:
    void compress(const uint8_t block[SHA1_BLOCK_BYTES]) noexcept;

    std::array<uint32_t, 5> state_{0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U};
    std::array<uint8_t, SHA1_BLOCK_BYTES> buffer_{};
    size_t buffered_ = 0;
    uint64_t totalBits_ = 0;
};

// Precomputed inner and outer SHA-1 states for one HMAC key, so per-packet MACs
// never re-hash the key pads and allocate nothing.
class HmacSha1Key {
  public:
    HmacSha1Key() noexcept = default;
    explicit HmacSha1Key(std::span<const uint8_t> key) noexcept;

    Sha1Digest mac(std::span<const uint8_t> data) const noexcept;
    Sha1Digest mac(std::span<const uint8_t> first, std::span<const uint8_t> second) const noexcept;

  private:
    Sha1 inner_;
    Sha1 outer_;
};

Sha1Digest hmacSha1(std::span<const uint8_t> key, std::span<const uint8_t> data) noexcept;

// Constant-time equality over equal-length spans.
bool constantTimeEqual(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept;

// IEEE 802.3 CRC-32 (RFC 5389 FINGERPRINT).
uint32_t crc32(std::span<const uint8_t> data) noexcept;

} // namespace satellite::cast
