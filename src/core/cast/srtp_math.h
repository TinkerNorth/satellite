// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure, allocation-free SRTP / SRTCP wire math (RFC 3711, RFC 7714):
// RTP header length parsing, ROC index estimation (RFC 3711 Appendix A),
// KDF PRF input construction, and AES-GCM / AES-CM IV formation.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace satellite::cast {

inline constexpr uint8_t SRTP_LABEL_ENCR = 0x00;
inline constexpr uint8_t SRTP_LABEL_AUTH = 0x01;
inline constexpr uint8_t SRTP_LABEL_SALT = 0x02;
inline constexpr uint8_t SRTCP_LABEL_ENCR = 0x03;
inline constexpr uint8_t SRTCP_LABEL_AUTH = 0x04;
inline constexpr uint8_t SRTCP_LABEL_SALT = 0x05;

inline constexpr size_t SRTP_GCM_SALT_BYTES = 12;
inline constexpr size_t SRTP_GCM_IV_BYTES = 12;
inline constexpr size_t SRTP_GCM_TAG_BYTES = 16;

inline constexpr size_t SRTP_CM_SALT_BYTES = 14;
inline constexpr size_t SRTP_CM_IV_BYTES = 16;
inline constexpr size_t SRTP_CM_AUTH_KEY_BYTES = 20;
inline constexpr size_t SRTP_CM_TAG_BYTES = 10;

inline constexpr size_t SRTCP_HEADER_BYTES = 8;
inline constexpr size_t SRTCP_INDEX_BYTES = 4;
inline constexpr uint32_t SRTCP_ENCRYPT_BIT = 0x80000000U;
inline constexpr uint32_t SRTCP_INDEX_MASK = 0x7FFFFFFFU;

// Parses the RTP header length (fixed 12B + CSRCs + optional header extension).
// Returns 0 if `packet` is too short, not RTP v2, or has a truncated header/extension.
size_t rtpHeaderLength(std::span<const uint8_t> packet) noexcept;

struct EstimatedSrtpIndex {
    uint32_t roc = 0;
    uint64_t index = 0; // 48-bit (roc << 16) | seq
};

// RFC 3711 Appendix A packet index estimation from sequence number `seq` given current
// `roc` and highest received sequence number `sL`.
EstimatedSrtpIndex estimateSrtpIndex(uint16_t seq, uint32_t roc, uint16_t sL) noexcept;

// Builds the 16-byte AES-CM PRF initial counter block (kdr = 0) for `masterSalt`
// (12 bytes for AES-GCM or 14 bytes for AES-CM) and key derivation `label` (0x00..0x05).
std::array<uint8_t, 16> buildSrtpKdfIv(std::span<const uint8_t> masterSalt, uint8_t label) noexcept;

// RFC 7714 §8.1: 12-byte AES-GCM IV for SRTP.
std::array<uint8_t, SRTP_GCM_IV_BYTES>
buildGcmSrtpIv(std::span<const uint8_t, SRTP_GCM_SALT_BYTES> salt, uint32_t ssrc, uint32_t roc,
               uint16_t seq) noexcept;

// RFC 7714 §9.1: 12-byte AES-GCM IV for SRTCP (31-bit index; E-bit is masked off).
std::array<uint8_t, SRTP_GCM_IV_BYTES>
buildGcmSrtcpIv(std::span<const uint8_t, SRTP_GCM_SALT_BYTES> salt, uint32_t ssrc,
                uint32_t srtcpIndex31) noexcept;

// RFC 3711 §4.1.1: 16-byte AES-CM IV for SRTP (block counter starts at 0).
std::array<uint8_t, SRTP_CM_IV_BYTES>
buildCmSrtpIv(std::span<const uint8_t, SRTP_CM_SALT_BYTES> salt, uint32_t ssrc, uint32_t roc,
              uint16_t seq) noexcept;

// RFC 3711 §4.1.1 / §3.4: 16-byte AES-CM IV for SRTCP (31-bit index; E-bit masked off).
std::array<uint8_t, SRTP_CM_IV_BYTES>
buildCmSrtcpIv(std::span<const uint8_t, SRTP_CM_SALT_BYTES> salt, uint32_t ssrc,
               uint32_t srtcpIndex31) noexcept;

} // namespace satellite::cast
