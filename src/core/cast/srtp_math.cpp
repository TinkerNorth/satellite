// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/srtp_math.h"

#include "core/bits.h"

#include <algorithm>

namespace satellite::cast {

namespace {

constexpr size_t RTP_MIN_BYTES = 12;
constexpr uint8_t RTP_VERSION_MASK = 0xC0U;
constexpr uint8_t RTP_VERSION_2 = 0x80U;
constexpr uint8_t RTP_EXTENSION_BIT = 0x10U;
constexpr size_t KDF_LABEL_OFFSET = 7;

} // namespace

size_t rtpHeaderLength(std::span<const uint8_t> packet) noexcept {
    if (packet.size() < RTP_MIN_BYTES) return 0;
    if ((bits::u32(packet[0]) & RTP_VERSION_MASK) != RTP_VERSION_2) return 0;
    const auto csrcCount = static_cast<size_t>(bits::u32(packet[0]) & 0x0FU);
    size_t pos = RTP_MIN_BYTES + csrcCount * 4U;
    if (pos > packet.size()) return 0;
    if (bits::anySet(packet[0], RTP_EXTENSION_BIT)) {
        if (pos + 4U > packet.size()) return 0;
        const size_t extWords = bits::loadBe16(packet.data() + pos + 2);
        const size_t extBytes = 4U + extWords * 4U;
        if (extBytes > packet.size() - pos) return 0;
        pos += extBytes;
    }
    return pos;
}

EstimatedSrtpIndex estimateSrtpIndex(uint16_t seq, uint32_t roc, uint16_t sL) noexcept {
    const auto seqSigned = static_cast<int32_t>(seq);
    const auto sLSigned = static_cast<int32_t>(sL);
    uint32_t v = roc;
    if (sLSigned < 32768) {
        if (seqSigned - sLSigned > 32768 && roc > 0) v = roc - 1U;
    } else {
        if (sLSigned - 32768 > seqSigned) v = roc + 1U;
    }
    return {v, (uint64_t{v} << 16U) | uint64_t{seq}};
}

std::array<uint8_t, 16> buildSrtpKdfIv(std::span<const uint8_t> masterSalt,
                                       uint8_t label) noexcept {
    std::array<uint8_t, 16> iv{};
    const size_t n = std::min<size_t>(masterSalt.size(), SRTP_CM_SALT_BYTES);
    std::copy_n(masterSalt.begin(), n, iv.begin());
    iv[KDF_LABEL_OFFSET] = bits::lowByte(bits::u32(iv[KDF_LABEL_OFFSET]) ^ bits::u32(label));
    return iv;
}

std::array<uint8_t, SRTP_GCM_IV_BYTES>
buildGcmSrtpIv(std::span<const uint8_t, SRTP_GCM_SALT_BYTES> salt, uint32_t ssrc, uint32_t roc,
               uint16_t seq) noexcept {
    std::array<uint8_t, SRTP_GCM_IV_BYTES> iv{};
    bits::storeBe32(iv.data() + 2, ssrc);
    bits::storeBe32(iv.data() + 6, roc);
    bits::storeBe16(iv.data() + 10, seq);
    for (size_t i = 0; i < SRTP_GCM_IV_BYTES; ++i) {
        iv[i] = bits::lowByte(bits::u32(iv[i]) ^ bits::u32(salt[i]));
    }
    return iv;
}

std::array<uint8_t, SRTP_GCM_IV_BYTES>
buildGcmSrtcpIv(std::span<const uint8_t, SRTP_GCM_SALT_BYTES> salt, uint32_t ssrc,
                uint32_t srtcpIndex31) noexcept {
    std::array<uint8_t, SRTP_GCM_IV_BYTES> iv{};
    bits::storeBe32(iv.data() + 2, ssrc);
    bits::storeBe32(iv.data() + 8, srtcpIndex31 & SRTCP_INDEX_MASK);
    for (size_t i = 0; i < SRTP_GCM_IV_BYTES; ++i) {
        iv[i] = bits::lowByte(bits::u32(iv[i]) ^ bits::u32(salt[i]));
    }
    return iv;
}

std::array<uint8_t, SRTP_CM_IV_BYTES>
buildCmSrtpIv(std::span<const uint8_t, SRTP_CM_SALT_BYTES> salt, uint32_t ssrc, uint32_t roc,
              uint16_t seq) noexcept {
    std::array<uint8_t, SRTP_CM_IV_BYTES> iv{};
    std::copy(salt.begin(), salt.end(), iv.begin());
    std::array<uint8_t, 10> counter{};
    bits::storeBe32(counter.data(), ssrc);
    bits::storeBe32(counter.data() + 4, roc);
    bits::storeBe16(counter.data() + 8, seq);
    for (size_t i = 0; i < counter.size(); ++i) {
        iv[4 + i] = bits::lowByte(bits::u32(iv[4 + i]) ^ bits::u32(counter[i]));
    }
    return iv;
}

std::array<uint8_t, SRTP_CM_IV_BYTES>
buildCmSrtcpIv(std::span<const uint8_t, SRTP_CM_SALT_BYTES> salt, uint32_t ssrc,
               uint32_t srtcpIndex31) noexcept {
    std::array<uint8_t, SRTP_CM_IV_BYTES> iv{};
    std::copy(salt.begin(), salt.end(), iv.begin());
    std::array<uint8_t, 4> ssrcBytes{};
    bits::storeBe32(ssrcBytes.data(), ssrc);
    for (size_t i = 0; i < 4; ++i) {
        iv[4 + i] = bits::lowByte(bits::u32(iv[4 + i]) ^ bits::u32(ssrcBytes[i]));
    }
    std::array<uint8_t, 4> idxBytes{};
    bits::storeBe32(idxBytes.data(), srtcpIndex31 & SRTCP_INDEX_MASK);
    for (size_t i = 0; i < 4; ++i) {
        iv[10 + i] = bits::lowByte(bits::u32(iv[10 + i]) ^ bits::u32(idxBytes[i]));
    }
    return iv;
}

} // namespace satellite::cast
