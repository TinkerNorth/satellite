// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core cryptographic & DTLS-SRTP port consumed by ScreenService and
// CastSessionSupervisor so src/app/ stays 100% free of <sodium.h>, OpenSSL,
// net/media_crypto.h, net/dtls_transport.h, and net/srtp_session.h.
#pragma once

#include "core/cast/webrtc_sdp.h"
#include "core/screen/media_wire.h"
#include "core/screen/stream_params.h"
#include "core/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace satellite::screen {

inline constexpr size_t STREAM_SALT_BYTES = 16;
inline constexpr size_t VIEWER_TAG_BYTES = 8;
using StreamSalt = std::array<uint8_t, STREAM_SALT_BYTES>;
using ViewerTag = std::array<uint8_t, VIEWER_TAG_BYTES>;
using MediaKeyBytes = std::array<uint8_t, CRYPTO_KEY_SIZE>;

// Wire-binding direction tags for deriveMediaKey (must match net/media_crypto.cpp!).
enum class MediaDirection : uint8_t {
    ClientToHost = 0x00,
    HostToClient = 0x01,
};

enum class SrtpProfile : uint8_t {
    Aes128Gcm,
    Aes256Gcm,
    Aes128CmSha1_80,
};

struct SrtpKeySide {
    std::array<uint8_t, 32> key{};
    size_t keyLen = 0;
    std::array<uint8_t, 14> salt{};
    size_t saltLen = 0;
};

struct SrtpKeyMaterial {
    SrtpProfile profile = SrtpProfile::Aes128Gcm;
    SrtpKeySide localOutbound; // server_write (DTLS passive server -> peer)
    SrtpKeySide remoteInbound; // client_write (peer -> DTLS passive server)
};

enum class DtlsTransportState : uint8_t {
    Handshaking,
    Established,
    Closed,
    Failed,
};

class IScreenDtlsIdentity {
  public:
    virtual ~IScreenDtlsIdentity() = default;
    virtual const cast::Fingerprint& fingerprint() const noexcept = 0;
};

class IScreenDtlsTransport {
  public:
    static constexpr size_t MAX_DATAGRAM_BYTES = 1200;

    virtual ~IScreenDtlsTransport() = default;
    virtual DtlsTransportState state() const noexcept = 0;
    virtual const std::optional<SrtpKeyMaterial>& srtpKeys() const noexcept = 0;
    virtual void feed(std::span<const uint8_t> datagram) = 0;
    virtual std::optional<uint32_t> nextTimeoutMs() const noexcept = 0;
    virtual void handleTimeout() = 0;
    virtual void shutdown() = 0;
    virtual size_t pollOutgoing(std::span<uint8_t> out) noexcept = 0;
    virtual size_t readApplicationData(std::span<uint8_t> out) noexcept = 0;
    virtual bool writeApplicationData(std::span<const uint8_t> data) = 0;
};

class IScreenCryptoPort {
  public:
    virtual ~IScreenCryptoPort() = default;

    virtual void randomBytes(uint8_t* dst, size_t len) noexcept = 0;
    virtual uint32_t randomU32() noexcept = 0;
    virtual uint32_t randomNonZero32() noexcept {
        uint32_t v = 0U;
        while (v == 0U) { v = randomU32(); }
        return v;
    }
    virtual std::string randomIceToken(size_t length) = 0;
    virtual void secureZero(void* dst, size_t len) noexcept = 0;

    virtual MediaKeyBytes deriveMediaKey(const CryptoKey& pairingKey, const StreamSalt& streamSalt,
                                         const ViewerSalt& viewerSalt, MediaDirection direction,
                                         uint32_t streamId) const noexcept = 0;
    virtual ViewerTag viewerTag(const ViewerSalt& viewerSalt) const noexcept = 0;
    virtual bool aes256GcmAvailable() const noexcept = 0;

    virtual std::unique_ptr<IScreenDtlsIdentity> generateDtlsIdentity() = 0;
    virtual std::unique_ptr<IScreenDtlsTransport>
    createDtlsServer(const IScreenDtlsIdentity& identity,
                     const cast::Fingerprint& expectedRemoteFingerprint) = 0;
};

// Default production crypto adapter (defined in src/net/screen_crypto_adapter.cpp).
IScreenCryptoPort& defaultScreenCryptoPort() noexcept;

std::string encodeBase64DataUrl(std::string_view mimeType, std::string_view bytes,
                                size_t maxTotalBytes);

} // namespace satellite::screen
