// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/sha1_hmac.h"

#include "core/bits.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace satellite::cast {

namespace {

constexpr uint32_t CRC32_POLY = 0xEDB88320U;

constexpr std::array<uint32_t, 256> CRC32_TABLE = []() constexpr noexcept {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256U; ++i) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            c = (c & 1U) != 0U ? (CRC32_POLY ^ (c >> 1U)) : (c >> 1U);
        }
        table[i] = c;
    }
    return table;
}();

} // namespace

void Sha1::compress(const uint8_t block[SHA1_BLOCK_BYTES]) noexcept {
    std::array<uint32_t, 80> w{};
    for (size_t i = 0; i < 16; ++i) { w[i] = bits::loadBe32(block + i * 4); }
    for (size_t i = 16; i < 80; ++i) {
        w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];
    uint32_t e = state_[4];

    for (size_t i = 0; i < 80; ++i) {
        uint32_t f = 0;
        uint32_t k = 0;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        const uint32_t temp = std::rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = std::rotl(b, 30);
        b = a;
        a = temp;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
}

void Sha1::update(std::span<const uint8_t> data) noexcept {
    if (data.empty()) return;
    totalBits_ += static_cast<uint64_t>(data.size()) * 8ULL;
    size_t offset = 0;
    if (buffered_ > 0) {
        const size_t take = std::min(SHA1_BLOCK_BYTES - buffered_, data.size());
        std::copy_n(data.data(), take, buffer_.data() + buffered_);
        buffered_ += take;
        offset += take;
        if (buffered_ == SHA1_BLOCK_BYTES) {
            compress(buffer_.data());
            buffered_ = 0;
        }
    }
    while (data.size() - offset >= SHA1_BLOCK_BYTES) {
        compress(data.data() + offset);
        offset += SHA1_BLOCK_BYTES;
    }
    const size_t remaining = data.size() - offset;
    if (remaining > 0) {
        std::copy_n(data.data() + offset, remaining, buffer_.data());
        buffered_ = remaining;
    }
}

Sha1Digest Sha1::finish() noexcept {
    buffer_[buffered_++] = 0x80U;
    if (buffered_ > SHA1_BLOCK_BYTES - 8) {
        std::fill(buffer_.begin() + static_cast<std::ptrdiff_t>(buffered_), buffer_.end(),
                  uint8_t{0});
        compress(buffer_.data());
        buffered_ = 0;
    }
    std::fill(buffer_.begin() + static_cast<std::ptrdiff_t>(buffered_),
              buffer_.begin() + static_cast<std::ptrdiff_t>(SHA1_BLOCK_BYTES - 8), uint8_t{0});
    bits::storeBe64(buffer_.data() + (SHA1_BLOCK_BYTES - 8), totalBits_);
    compress(buffer_.data());

    Sha1Digest digest{};
    for (size_t i = 0; i < 5; ++i) { bits::storeBe32(digest.data() + i * 4, state_[i]); }
    return digest;
}

HmacSha1Key::HmacSha1Key(std::span<const uint8_t> key) noexcept {
    std::array<uint8_t, SHA1_BLOCK_BYTES> block{};
    if (key.size() > SHA1_BLOCK_BYTES) {
        Sha1 hash;
        hash.update(key);
        const Sha1Digest hashed = hash.finish();
        std::copy(hashed.begin(), hashed.end(), block.begin());
    } else {
        std::copy(key.begin(), key.end(), block.begin());
    }

    std::array<uint8_t, SHA1_BLOCK_BYTES> ipad{};
    std::array<uint8_t, SHA1_BLOCK_BYTES> opad{};
    for (size_t i = 0; i < SHA1_BLOCK_BYTES; ++i) {
        ipad[i] = bits::lowByte(bits::u32(block[i]) ^ 0x36U);
        opad[i] = bits::lowByte(bits::u32(block[i]) ^ 0x5CU);
    }
    inner_.update(ipad);
    outer_.update(opad);
}

Sha1Digest HmacSha1Key::mac(std::span<const uint8_t> data) const noexcept { return mac(data, {}); }

Sha1Digest HmacSha1Key::mac(std::span<const uint8_t> first,
                            std::span<const uint8_t> second) const noexcept {
    Sha1 in = inner_;
    in.update(first);
    in.update(second);
    const Sha1Digest innerDigest = in.finish();
    Sha1 out = outer_;
    out.update(innerDigest);
    return out.finish();
}

Sha1Digest hmacSha1(std::span<const uint8_t> key, std::span<const uint8_t> data) noexcept {
    const HmacSha1Key prepared(key);
    return prepared.mac(data);
}

bool constantTimeEqual(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    volatile uint32_t diff = 0U;
    for (size_t i = 0; i < a.size(); ++i) {
        const uint32_t x = bits::u32(a[i]) ^ bits::u32(b[i]);
        diff = diff | x;
    }
    uint32_t result = diff;
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : "+r"(result));
#endif
    return result == 0U;
}

uint32_t crc32(std::span<const uint8_t> data) noexcept {
    uint32_t crc = 0xFFFFFFFFU;
    for (const uint8_t byte : data) {
        const uint32_t index = (crc ^ bits::u32(byte)) & 0xFFU;
        crc = CRC32_TABLE[index] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

} // namespace satellite::cast
