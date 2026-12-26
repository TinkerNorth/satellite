// SPDX-License-Identifier: LGPL-3.0-or-later

// SRTP and SRTCP sealer / opener supporting AEAD_AES_128_GCM, AEAD_AES_256_GCM
// (RFC 7714), and AES_128_CM_HMAC_SHA1_80 (RFC 3711).
// Cipher contexts and derived keys are created once off the hot threads; protect and
// unprotect run completely in place with zero heap allocations.
#pragma once

#include "core/cast/sha1_hmac.h"
#include "core/cast/srtp_math.h"
#include "core/screen/replay_window.h"
#include "net/dtls_transport.h"
#include "net/openssl_handles.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace satellite::net {

using CipherCtxHandle = OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free>;

struct SrtpDerivedKeys {
    SrtpProfile profile = SrtpProfile::Aes128Gcm;
    std::array<uint8_t, 32> rtpKey{};
    size_t keyLen = 0;
    std::array<uint8_t, 14> rtpSalt{};
    size_t saltLen = 0;
    std::array<uint8_t, cast::SRTP_CM_AUTH_KEY_BYTES> rtpAuthKey{};
    std::array<uint8_t, 32> rtcpKey{};
    std::array<uint8_t, 14> rtcpSalt{};
    std::array<uint8_t, cast::SRTP_CM_AUTH_KEY_BYTES> rtcpAuthKey{};
};

// Runs the RFC 3711 §4.3.3 / RFC 6188 AES-CM PRF into `out` (arbitrary length).
bool srtpAesCmPrf(SrtpProfile profile, std::span<const uint8_t> masterKey,
                  std::span<const uint8_t> masterSalt, uint8_t label,
                  std::span<uint8_t> out) noexcept;

// Derives SRTP and SRTCP session keys from master key + master salt (RFC 3711 §4.3 /
// RFC 7714 §11). Runs off the hot threads.
std::optional<SrtpDerivedKeys> deriveSrtpSessionKeys(SrtpProfile profile,
                                                     std::span<const uint8_t> masterKey,
                                                     std::span<const uint8_t> masterSalt);

class SrtpSession {
  public:
    enum class Direction : uint8_t { Protect, Unprotect };

    // Overhead added on the wire to an RTP or RTCP packet.
    static constexpr size_t MAX_SRTP_OVERHEAD_BYTES = cast::SRTP_GCM_TAG_BYTES;
    static constexpr size_t MAX_SRTCP_OVERHEAD_BYTES =
        cast::SRTP_GCM_TAG_BYTES + cast::SRTCP_INDEX_BYTES;

    // Creates a session by deriving session keys from master key + master salt.
    static std::unique_ptr<SrtpSession> create(SrtpProfile profile,
                                               std::span<const uint8_t> masterKey,
                                               std::span<const uint8_t> masterSalt,
                                               Direction direction);

    // Creates a session directly from pre-derived session keys (used to verify RFC 7714
    // §16/§17 vectors which supply session key + salt directly).
    static std::unique_ptr<SrtpSession> fromDerivedKeys(const SrtpDerivedKeys& keys,
                                                        Direction direction);

    ~SrtpSession();
    SrtpSession(const SrtpSession&) = delete;
    SrtpSession& operator=(const SrtpSession&) = delete;

    SrtpProfile profile() const noexcept { return profile_; }

    // Protects an RTP packet in place inside `buf` (capacity >= plainLen + 16).
    // Automatically tracks per-SSRC ROC rollover. If `rocOut` is non-null, writes the ROC
    // used so a caller can store it for NACK retransmissions. Returns protected length or 0.
    size_t protectRtp(std::span<uint8_t> buf, size_t plainLen, uint32_t* rocOut = nullptr) noexcept;

    // Protects an RTP packet in place using an explicit `roc` (for NACK retransmissions
    // and deterministic RFC vector verification). Does not modify per-SSRC ROC state.
    size_t protectRtpWithRoc(std::span<uint8_t> buf, size_t plainLen, uint32_t roc) noexcept;

    // Verifies and decrypts an SRTP packet in place (checks per-SSRC replay window and
    // authenticates before accepting). Returns plaintext RTP length or 0 on failure.
    size_t unprotectRtp(std::span<uint8_t> buf, size_t packetLen) noexcept;

    // Protects an RTCP packet in place with auto-incrementing 31-bit SRTCP index (E=1).
    // Returns protected length or 0 if index limit reached or buffer too small.
    size_t protectRtcp(std::span<uint8_t> buf, size_t plainLen) noexcept;

    // Protects an RTCP packet in place using an explicit 31-bit `index31` and `encrypt` flag
    // (for RFC 7714 §17 vectors). Does not advance the internal SRTCP index.
    size_t protectRtcpWithIndex(std::span<uint8_t> buf, size_t plainLen, uint32_t index31,
                                bool encrypt = true) noexcept;

    // Verifies (31-bit replay window + constant-time tag) and decrypts an SRTCP packet in
    // place. Supports both encrypted (E=1) and authenticated-only (E=0) SRTCP.
    // Returns plaintext RTCP length or 0 on replay/forgery/malformed input.
    size_t unprotectRtcp(std::span<uint8_t> buf, size_t packetLen) noexcept;

  private:
    static constexpr size_t MAX_SSRCS = 8;

    struct SsrcState {
        uint32_t ssrc = 0;
        uint32_t roc = 0;
        uint16_t highestSeq = 0;
        bool active = false;
        screen::ReplayWindow replay;
        screen::ReplayWindow rtcpReplay;
    };

    SrtpSession() = default;
    SsrcState* findSsrc(uint32_t ssrc) noexcept;
    bool hasFreeSsrcSlot() const noexcept;
    SsrcState* findOrCreateSsrc(uint32_t ssrc) noexcept;

    SrtpProfile profile_ = SrtpProfile::Aes128Gcm;
    Direction direction_ = Direction::Protect;
    CipherCtxHandle rtpCtx_;
    CipherCtxHandle rtcpCtx_;
    std::array<uint8_t, cast::SRTP_CM_SALT_BYTES> rtpSalt_{};
    std::array<uint8_t, cast::SRTP_CM_SALT_BYTES> rtcpSalt_{};
    size_t saltLen_ = 0;
    cast::HmacSha1Key rtpAuth_;
    cast::HmacSha1Key rtcpAuth_;

    std::array<SsrcState, MAX_SSRCS> ssrcs_{};
    uint32_t txRtcpIndex_ = 0;
};

} // namespace satellite::net
