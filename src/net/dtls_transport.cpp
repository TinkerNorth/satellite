// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/dtls_transport.h"

#include "core/bits.h"
#include "core/cast/sha1_hmac.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/srtp.h>

#include <algorithm>
#include <cstring>

namespace satellite::net {

namespace {

constexpr const char* DTLS_SRTP_PROFILES =
    "SRTP_AEAD_AES_128_GCM:SRTP_AEAD_AES_256_GCM:SRTP_AES128_CM_SHA1_80";
constexpr const char* DTLS_SRTP_EXPORTER_LABEL = "EXTRACTOR-dtls_srtp";
constexpr size_t DTLS_RECORD_HEADER_BYTES = 13;
constexpr long CERT_NOT_BEFORE_OFFSET_S = -86'400L;     // 1 day skew grace
constexpr long CERT_NOT_AFTER_OFFSET_S = 30L * 86'400L; // 30 days

// WebRTC peers use ephemeral self-signed certificates whose trust comes from the
// SDP SHA-256 fingerprint verified in constant time in verifyPeerAndExportKeys().
int acceptSelfSignedPeer(int /*preverifyOk*/, X509_STORE_CTX* /*store*/) noexcept { return 1; }

// Start DTLS retransmissions at 250 ms (doubling to 4 s) for brisk LAN recovery.
unsigned int dtlsRetransmitTimerUs(SSL* /*ssl*/, unsigned int timerUs) noexcept {
    if (timerUs == 0U) return 250'000U;
    return std::min(timerUs * 2U, 4'000'000U);
}

std::optional<SrtpProfile> mapSrtpProfile(unsigned long id) noexcept {
    switch (id) {
    case SRTP_AEAD_AES_128_GCM:
        return SrtpProfile::Aes128Gcm;
    case SRTP_AEAD_AES_256_GCM:
        return SrtpProfile::Aes256Gcm;
    case SRTP_AES128_CM_SHA1_80:
        return SrtpProfile::Aes128CmSha1_80;
    default:
        return std::nullopt;
    }
}

void profileKeySizes(SrtpProfile profile, size_t& keyLen, size_t& saltLen) noexcept {
    switch (profile) {
    case SrtpProfile::Aes128Gcm:
        keyLen = 16;
        saltLen = 12;
        return;
    case SrtpProfile::Aes256Gcm:
        keyLen = 32;
        saltLen = 12;
        return;
    case SrtpProfile::Aes128CmSha1_80:
        keyLen = 16;
        saltLen = 14;
        return;
    }
}

} // namespace

std::optional<EphemeralDtlsIdentity> EphemeralDtlsIdentity::generate() {
    KeyHandle key(EVP_EC_gen("P-256"));
    if (!key) return std::nullopt;

    X509Handle cert(X509_new());
    if (!cert) return std::nullopt;
    if (X509_set_version(cert.get(), 2) != 1) return std::nullopt;

    std::array<uint8_t, 8> serialBytes{};
    if (RAND_bytes(serialBytes.data(), static_cast<int>(serialBytes.size())) != 1) {
        return std::nullopt;
    }
    // Positive 63-bit serial number.
    uint64_t serial = bits::loadBe64(serialBytes.data()) & 0x7FFFFFFFFFFFFFFFULL;
    if (serial == 0) serial = 1;
    if (ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert.get()), serial) != 1) {
        return std::nullopt;
    }

    if (X509_gmtime_adj(X509_getm_notBefore(cert.get()), CERT_NOT_BEFORE_OFFSET_S) == nullptr ||
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), CERT_NOT_AFTER_OFFSET_S) == nullptr) {
        return std::nullopt;
    }

    X509NameHandle name(X509_NAME_new());
    if (!name) return std::nullopt;
    const auto* cn = reinterpret_cast<const unsigned char*>("satellite-cast");
    if (X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, cn, -1, -1, 0) != 1) {
        return std::nullopt;
    }
    if (X509_set_subject_name(cert.get(), name.get()) != 1) return std::nullopt;
    if (X509_set_issuer_name(cert.get(), name.get()) != 1) return std::nullopt;
    if (X509_set_pubkey(cert.get(), key.get()) != 1) return std::nullopt;
    if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) return std::nullopt;

    EphemeralDtlsIdentity id;
    unsigned int digestLen = 0;
    if (X509_digest(cert.get(), EVP_sha256(), id.fingerprint.data(), &digestLen) != 1 ||
        digestLen != id.fingerprint.size()) {
        return std::nullopt;
    }
    id.key = std::move(key);
    id.cert = std::move(cert);
    return id;
}

std::unique_ptr<DtlsTransport>
DtlsTransport::createServer(const EphemeralDtlsIdentity& identity,
                            const cast::Fingerprint& expectedRemoteFingerprint) {
    if (!identity.key || !identity.cert) return nullptr;

    SslContextHandle ctx(SSL_CTX_new(DTLS_server_method()));
    if (!ctx) return nullptr;
    // WebRTC DTLS-SRTP (RFC 5764 / RFC 8827) runs over DTLS 1.2 13-byte records; cap
    // max version so OpenSSL 4.1+ does not negotiate DTLS 1.3 short-header records.
    if (SSL_CTX_set_min_proto_version(ctx.get(), DTLS1_2_VERSION) != 1) return nullptr;
    if (SSL_CTX_set_max_proto_version(ctx.get(), DTLS1_2_VERSION) != 1) return nullptr;
    SSL_CTX_set_read_ahead(ctx.get(), 1);
    if (SSL_CTX_use_certificate(ctx.get(), identity.cert.get()) != 1) return nullptr;
    if (SSL_CTX_use_PrivateKey(ctx.get(), identity.key.get()) != 1) return nullptr;
    if (SSL_CTX_check_private_key(ctx.get()) != 1) return nullptr;
    if (SSL_CTX_set_tlsext_use_srtp(ctx.get(), DTLS_SRTP_PROFILES) != 0) return nullptr;
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                       acceptSelfSignedPeer);

    SslHandle ssl(SSL_new(ctx.get()));
    if (!ssl) return nullptr;

    BIO* rbio = BIO_new(BIO_s_mem());
    BIO* wbio = BIO_new(BIO_s_mem());
    if (rbio == nullptr || wbio == nullptr) {
        if (rbio != nullptr) BIO_free(rbio);
        if (wbio != nullptr) BIO_free(wbio);
        return nullptr;
    }
    BIO_set_mem_eof_return(rbio, -1);
    BIO_set_mem_eof_return(wbio, -1);
    SSL_set_bio(ssl.get(), rbio, wbio);
    SSL_set_accept_state(ssl.get());
    SSL_set_options(ssl.get(), SSL_OP_NO_QUERY_MTU);
    DTLS_set_link_mtu(ssl.get(), static_cast<long>(MAX_DATAGRAM_BYTES));
    DTLS_set_timer_cb(ssl.get(), dtlsRetransmitTimerUs);

    std::unique_ptr<DtlsTransport> out(new DtlsTransport());
    out->ctx_ = std::move(ctx);
    out->ssl_ = std::move(ssl);
    out->rbio_ = rbio;
    out->wbio_ = wbio;
    out->expectedRemote_ = expectedRemoteFingerprint;
    return out;
}

DtlsTransport::~DtlsTransport() {
    if (keys_) {
        OPENSSL_cleanse(keys_->localOutbound.key.data(), keys_->localOutbound.key.size());
        OPENSSL_cleanse(keys_->localOutbound.salt.data(), keys_->localOutbound.salt.size());
        OPENSSL_cleanse(keys_->remoteInbound.key.data(), keys_->remoteInbound.key.size());
        OPENSSL_cleanse(keys_->remoteInbound.salt.data(), keys_->remoteInbound.salt.size());
    }
}

void DtlsTransport::feed(std::span<const uint8_t> datagram) {
    if (datagram.empty() || state_ == State::Failed || state_ == State::Closed) return;
    const int written = BIO_write(rbio_, datagram.data(), static_cast<int>(datagram.size()));
    if (written <= 0) {
        fail();
        return;
    }
    step();
}

std::optional<uint32_t> DtlsTransport::nextTimeoutMs() const noexcept {
    if (state_ != State::Handshaking || !ssl_) return std::nullopt;
    timeval tv{};
    if (DTLSv1_get_timeout(ssl_.get(), &tv) != 1) return std::nullopt;
    const int64_t ms = static_cast<int64_t>(tv.tv_sec) * 1000LL +
                       (static_cast<int64_t>(tv.tv_usec) + 999LL) / 1000LL;
    return static_cast<uint32_t>(std::clamp<int64_t>(ms, 0, 60'000));
}

void DtlsTransport::handleTimeout() {
    if (state_ != State::Handshaking || !ssl_) return;
    const int rc = DTLSv1_handle_timeout(ssl_.get());
    drainWbio();
    if (rc < 0) {
        fail();
        return;
    }
    if (rc > 0) step();
}

void DtlsTransport::shutdown() {
    if (!ssl_ || state_ == State::Closed) return;
    if (state_ == State::Established || state_ == State::Handshaking) {
        const int rc = SSL_shutdown(ssl_.get());
        if (rc < 0) ERR_clear_error();
        drainWbio();
    }
    state_ = State::Closed;
}

size_t DtlsTransport::pollOutgoing(std::span<uint8_t> out) noexcept {
    if (outgoing_.empty()) return 0;
    const std::vector<uint8_t>& front = outgoing_.front();
    if (out.size() < front.size()) return 0;
    std::copy(front.begin(), front.end(), out.begin());
    const size_t n = front.size();
    outgoing_.pop_front();
    return n;
}

size_t DtlsTransport::readApplicationData(std::span<uint8_t> out) noexcept {
    if (inboundAppData_.empty()) return 0;
    const std::vector<uint8_t>& front = inboundAppData_.front();
    if (out.size() < front.size()) return 0;
    std::copy(front.begin(), front.end(), out.begin());
    const size_t n = front.size();
    inboundAppData_.pop_front();
    return n;
}

bool DtlsTransport::writeApplicationData(std::span<const uint8_t> data) {
    if (state_ != State::Established || !ssl_ || data.empty()) return false;
    ERR_clear_error();
    const int rc = SSL_write(ssl_.get(), data.data(), static_cast<int>(data.size()));
    drainWbio();
    if (rc > 0) return true;
    const int err = SSL_get_error(ssl_.get(), rc);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return false;
    fail();
    return false;
}

void DtlsTransport::step() {
    if (state_ == State::Handshaking) {
        ERR_clear_error();
        const int rc = SSL_do_handshake(ssl_.get());
        drainWbio();
        if (rc == 1) {
            verifyPeerAndExportKeys();
            return;
        }
        const int err = SSL_get_error(ssl_.get(), rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return;
        fail();
        return;
    }

    if (state_ == State::Established) {
        // Read decrypted DTLS application data (SCTP for WebRTC DataChannel)
        // and process any post-handshake DTLS alerts (close_notify / fatal).
        constexpr size_t MAX_QUEUED_APP_DATAGRAMS = 64U;
        std::array<uint8_t, 2048> buf{};
        while (true) {
            ERR_clear_error();
            const int rc = SSL_read(ssl_.get(), buf.data(), static_cast<int>(buf.size()));
            drainWbio();
            if (rc > 0) {
                if (inboundAppData_.size() < MAX_QUEUED_APP_DATAGRAMS) {
                    inboundAppData_.emplace_back(buf.begin(), buf.begin() + rc);
                }
                continue;
            }
            const int err = SSL_get_error(ssl_.get(), rc);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return;
            if (err == SSL_ERROR_ZERO_RETURN ||
                bits::anySet(static_cast<unsigned int>(SSL_get_shutdown(ssl_.get())),
                             static_cast<unsigned int>(SSL_RECEIVED_SHUTDOWN))) {
                state_ = State::Closed;
                return;
            }
            fail();
            return;
        }
    }
}

void DtlsTransport::verifyPeerAndExportKeys() {
    const X509Handle peer(SSL_get1_peer_certificate(ssl_.get()));
    if (!peer) {
        fail();
        return;
    }
    cast::Fingerprint actual{};
    unsigned int digestLen = 0;
    if (X509_digest(peer.get(), EVP_sha256(), actual.data(), &digestLen) != 1 ||
        digestLen != actual.size()) {
        fail();
        return;
    }
    if (!cast::constantTimeEqual(actual, expectedRemote_)) {
        fail();
        return;
    }

    const SRTP_PROTECTION_PROFILE* chosen = SSL_get_selected_srtp_profile(ssl_.get());
    if (chosen == nullptr) {
        fail();
        return;
    }
    const std::optional<SrtpProfile> profile = mapSrtpProfile(chosen->id);
    if (!profile) {
        fail();
        return;
    }

    size_t keyLen = 0;
    size_t saltLen = 0;
    profileKeySizes(*profile, keyLen, saltLen);
    const size_t total = 2U * (keyLen + saltLen);
    std::array<uint8_t, 128> exported{};
    if (total > exported.size()) {
        fail();
        return;
    }
    const int ok =
        SSL_export_keying_material(ssl_.get(), exported.data(), total, DTLS_SRTP_EXPORTER_LABEL,
                                   std::strlen(DTLS_SRTP_EXPORTER_LABEL), nullptr, 0, 0);
    if (ok != 1) {
        OPENSSL_cleanse(exported.data(), exported.size());
        fail();
        return;
    }

    // RFC 5764 §4.2: client_write_key || server_write_key || client_write_salt ||
    // server_write_salt.
    SrtpKeyMaterial mat;
    mat.profile = *profile;
    mat.remoteInbound.keyLen = keyLen;
    mat.remoteInbound.saltLen = saltLen;
    mat.localOutbound.keyLen = keyLen;
    mat.localOutbound.saltLen = saltLen;

    size_t off = 0;
    std::copy_n(exported.data() + off, keyLen, mat.remoteInbound.key.data());
    off += keyLen;
    std::copy_n(exported.data() + off, keyLen, mat.localOutbound.key.data());
    off += keyLen;
    std::copy_n(exported.data() + off, saltLen, mat.remoteInbound.salt.data());
    off += saltLen;
    std::copy_n(exported.data() + off, saltLen, mat.localOutbound.salt.data());
    OPENSSL_cleanse(exported.data(), exported.size());

    keys_ = mat;
    state_ = State::Established;
}

void DtlsTransport::drainWbio() {
    while (true) {
        const size_t pending = BIO_ctrl_pending(wbio_);
        if (pending == 0) break;
        const size_t prev = rawOut_.size();
        rawOut_.resize(prev + pending);
        const int read = BIO_read(wbio_, rawOut_.data() + prev, static_cast<int>(pending));
        if (read <= 0) {
            rawOut_.resize(prev);
            break;
        }
        rawOut_.resize(prev + static_cast<size_t>(read));
    }

    // Split memory-BIO bytes cleanly along DTLS record boundaries, packing records into
    // <= MAX_DATAGRAM_BYTES UDP datagrams so no DTLS record is ever split mid-record.
    size_t pos = 0;
    std::vector<uint8_t> datagram;
    while (pos + DTLS_RECORD_HEADER_BYTES <= rawOut_.size()) {
        const uint16_t fragLen = bits::loadBe16(rawOut_.data() + pos + 11);
        const size_t recLen = DTLS_RECORD_HEADER_BYTES + fragLen;
        if (pos + recLen > rawOut_.size()) break;
        if (!datagram.empty() && datagram.size() + recLen > MAX_DATAGRAM_BYTES) {
            outgoing_.push_back(std::move(datagram));
            datagram.clear();
        }
        datagram.insert(datagram.end(), rawOut_.begin() + static_cast<std::ptrdiff_t>(pos),
                        rawOut_.begin() + static_cast<std::ptrdiff_t>(pos + recLen));
        pos += recLen;
    }
    if (!datagram.empty()) outgoing_.push_back(std::move(datagram));
    if (pos > 0) {
        rawOut_.erase(rawOut_.begin(), rawOut_.begin() + static_cast<std::ptrdiff_t>(pos));
    }
}

void DtlsTransport::fail() {
    if (ssl_ && state_ != State::Failed) {
        const int rc = SSL_shutdown(ssl_.get());
        if (rc < 0) ERR_clear_error();
        drainWbio();
    }
    keys_.reset();
    state_ = State::Failed;
}

} // namespace satellite::net
