// SPDX-License-Identifier: LGPL-3.0-or-later

// Passive DTLS-SRTP transport (RFC 5764 / RFC 7714) over OpenSSL memory BIOs.
// Always driven off the hot threads (on ScreenWorker). Generates an ephemeral
// in-memory ECDSA P-256 certificate per session and verifies the peer certificate's
// SHA-256 fingerprint in constant time against the SDP offer before exporting SRTP keys.
#pragma once

#include "core/cast/webrtc_sdp.h"
#include "net/openssl_handles.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

namespace satellite::net {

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

// Ephemeral in-memory ECDSA P-256 key and self-signed X.509 certificate.
struct EphemeralDtlsIdentity {
    KeyHandle key;
    X509Handle cert;
    cast::Fingerprint fingerprint{};

    static std::optional<EphemeralDtlsIdentity> generate();
};

class DtlsTransport {
  public:
    enum class State : uint8_t {
        Handshaking,
        Established,
        Closed,
        Failed,
    };

    static constexpr size_t MAX_DATAGRAM_BYTES = 1200;

    // Creates a passive (server-role) DTLS-SRTP transport expecting the peer's
    // certificate SHA-256 fingerprint to equal `expectedRemoteFingerprint`.
    static std::unique_ptr<DtlsTransport>
    createServer(const EphemeralDtlsIdentity& identity,
                 const cast::Fingerprint& expectedRemoteFingerprint);

    ~DtlsTransport();
    DtlsTransport(const DtlsTransport&) = delete;
    DtlsTransport& operator=(const DtlsTransport&) = delete;

    State state() const noexcept { return state_; }
    const std::optional<SrtpKeyMaterial>& srtpKeys() const noexcept { return keys_; }

    // Feeds one incoming DTLS datagram from the peer and advances handshake/alerts.
    void feed(std::span<const uint8_t> datagram);

    // Next DTLS retransmission timeout in milliseconds, if armed.
    std::optional<uint32_t> nextTimeoutMs() const noexcept;
    // Triggers OpenSSL DTLS retransmission handling when nextTimeoutMs() expires.
    void handleTimeout();

    // Sends a DTLS close_notify alert and moves to Closed.
    void shutdown();

    // Pops the next outgoing DTLS UDP datagram (<= MAX_DATAGRAM_BYTES when records fit).
    // Returns bytes written to `out`, or 0 when no datagrams are queued.
    size_t pollOutgoing(std::span<uint8_t> out) noexcept;

    // Decrypted DTLS application data (SCTP over DTLS for WebRTC DataChannel).
    size_t readApplicationData(std::span<uint8_t> out) noexcept;
    bool writeApplicationData(std::span<const uint8_t> data);

  private:
    DtlsTransport() = default;

    void step();
    void verifyPeerAndExportKeys();
    void drainWbio();
    void fail();

    SslContextHandle ctx_;
    SslHandle ssl_;
    BIO* rbio_ = nullptr; // owned by ssl_
    BIO* wbio_ = nullptr; // owned by ssl_
    cast::Fingerprint expectedRemote_{};
    State state_ = State::Handshaking;
    std::optional<SrtpKeyMaterial> keys_;
    std::vector<uint8_t> rawOut_;
    std::deque<std::vector<uint8_t>> outgoing_;
    std::deque<std::vector<uint8_t>> inboundAppData_;
};

} // namespace satellite::net
