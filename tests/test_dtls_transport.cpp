// SPDX-License-Identifier: LGPL-3.0-or-later
// Passive DTLS-SRTP transport tests: AEAD-GCM & AES-CM negotiation, peer SHA-256
// fingerprint verification/rejection, retransmission timeout recovery, and close_notify.
#include "core/bits.h"
#include "net/dtls_transport.h"
#include "net/srtp_session.h"
#include "test_util.h"

#include <openssl/err.h>
#include <openssl/srtp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

using namespace satellite::net;
using satellite::cast::Fingerprint;

namespace {

int acceptAny(int /*preverifyOk*/, X509_STORE_CTX* /*store*/) noexcept { return 1; }

struct TestDtlsClient {
    SslContextHandle ctx;
    SslHandle ssl;
    BIO* rbio = nullptr;
    BIO* wbio = nullptr;

    static std::optional<TestDtlsClient> create(const EphemeralDtlsIdentity& id,
                                                const char* srtpProfiles) {
        TestDtlsClient c;
        c.ctx.reset(SSL_CTX_new(DTLS_client_method()));
        if (!c.ctx) return std::nullopt;
        if (SSL_CTX_set_min_proto_version(c.ctx.get(), DTLS1_2_VERSION) != 1) return std::nullopt;
        SSL_CTX_set_read_ahead(c.ctx.get(), 1);
        if (SSL_CTX_use_certificate(c.ctx.get(), id.cert.get()) != 1) return std::nullopt;
        if (SSL_CTX_use_PrivateKey(c.ctx.get(), id.key.get()) != 1) return std::nullopt;
        if (SSL_CTX_set_tlsext_use_srtp(c.ctx.get(), srtpProfiles) != 0) return std::nullopt;
        SSL_CTX_set_verify(c.ctx.get(), SSL_VERIFY_PEER, acceptAny);

        c.ssl.reset(SSL_new(c.ctx.get()));
        if (!c.ssl) return std::nullopt;
        c.rbio = BIO_new(BIO_s_mem());
        c.wbio = BIO_new(BIO_s_mem());
        if (c.rbio == nullptr || c.wbio == nullptr) return std::nullopt;
        BIO_set_mem_eof_return(c.rbio, -1);
        BIO_set_mem_eof_return(c.wbio, -1);
        SSL_set_bio(c.ssl.get(), c.rbio, c.wbio);
        SSL_set_connect_state(c.ssl.get());
        SSL_set_options(c.ssl.get(), SSL_OP_NO_QUERY_MTU);
        DTLS_set_link_mtu(c.ssl.get(), 1200);
        return c;
    }

    int step() const {
        ERR_clear_error();
        return SSL_do_handshake(ssl.get());
    }

    std::vector<std::vector<uint8_t>> drainDatagrams() const {
        std::vector<uint8_t> raw;
        while (const size_t pending = BIO_ctrl_pending(wbio)) {
            const size_t prev = raw.size();
            raw.resize(prev + pending);
            const int n = BIO_read(wbio, raw.data() + prev, static_cast<int>(pending));
            if (n <= 0) {
                raw.resize(prev);
                break;
            }
            raw.resize(prev + static_cast<size_t>(n));
        }
        std::vector<std::vector<uint8_t>> packets;
        size_t pos = 0;
        while (pos + 13U <= raw.size()) {
            const uint16_t fragLen = satellite::bits::loadBe16(raw.data() + pos + 11U);
            const size_t recLen = 13U + fragLen;
            if (pos + recLen > raw.size()) break;
            packets.emplace_back(raw.begin() + static_cast<std::ptrdiff_t>(pos),
                                 raw.begin() + static_cast<std::ptrdiff_t>(pos + recLen));
            pos += recLen;
        }
        if (pos < raw.size()) {
            packets.emplace_back(raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.end());
        }
        return packets;
    }

    void feed(std::span<const uint8_t> d) const {
        if (!d.empty()) {
            const int w = BIO_write(rbio, d.data(), static_cast<int>(d.size()));
            EXPECT(w == static_cast<int>(d.size()));
        }
    }

    std::optional<SrtpKeyMaterial> exportClientKeys() const {
        const SRTP_PROTECTION_PROFILE* p = SSL_get_selected_srtp_profile(ssl.get());
        if (p == nullptr) return std::nullopt;
        SrtpKeyMaterial m;
        size_t keyLen = 16;
        size_t saltLen = 12;
        if (p->id == SRTP_AEAD_AES_128_GCM) {
            m.profile = SrtpProfile::Aes128Gcm;
        } else if (p->id == SRTP_AEAD_AES_256_GCM) {
            m.profile = SrtpProfile::Aes256Gcm;
            keyLen = 32;
        } else if (p->id == SRTP_AES128_CM_SHA1_80) {
            m.profile = SrtpProfile::Aes128CmSha1_80;
            saltLen = 14;
        } else {
            return std::nullopt;
        }
        std::array<uint8_t, 128> raw{};
        const size_t total = 2U * (keyLen + saltLen);
        if (SSL_export_keying_material(ssl.get(), raw.data(), total, "EXTRACTOR-dtls_srtp", 19,
                                       nullptr, 0, 0) != 1) {
            return std::nullopt;
        }
        // For client: client_write is outbound, server_write is inbound.
        m.localOutbound.keyLen = keyLen;
        m.localOutbound.saltLen = saltLen;
        m.remoteInbound.keyLen = keyLen;
        m.remoteInbound.saltLen = saltLen;
        size_t off = 0;
        std::copy_n(raw.data() + off, keyLen, m.localOutbound.key.data());
        off += keyLen;
        std::copy_n(raw.data() + off, keyLen, m.remoteInbound.key.data());
        off += keyLen;
        std::copy_n(raw.data() + off, saltLen, m.localOutbound.salt.data());
        off += saltLen;
        std::copy_n(raw.data() + off, saltLen, m.remoteInbound.salt.data());
        return m;
    }
};

void pumpHandshake(TestDtlsClient& client, DtlsTransport& server, bool dropFirstServerFlight) {
    std::array<uint8_t, 2048> srvPkt{};
    bool dropped = false;
    for (int round = 0; round < 30; ++round) {
        if (server.state() == DtlsTransport::State::Established &&
            SSL_is_init_finished(client.ssl.get()) == 1) {
            break;
        }
        if (server.state() == DtlsTransport::State::Failed) break;
        const int rc = client.step();
        if (rc <= 0) {
            const int err = SSL_get_error(client.ssl.get(), rc);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) break;
        }
        for (const auto& pkt : client.drainDatagrams()) { server.feed(pkt); }

        size_t n = 0;
        bool hadServerPkt = false;
        while ((n = server.pollOutgoing(srvPkt)) > 0) {
            hadServerPkt = true;
            EXPECT(n <= DtlsTransport::MAX_DATAGRAM_BYTES);
            if (dropFirstServerFlight && !dropped) continue;
            client.feed(std::span(srvPkt).first(n));
        }
        if (dropFirstServerFlight && !dropped && hadServerPkt) {
            dropped = true;
            // Wait for OpenSSL's DTLS retransmit timer to expire, then call handleTimeout.
            const auto timeoutMs = server.nextTimeoutMs();
            EXPECT(timeoutMs.has_value());
            if (timeoutMs) {
                std::this_thread::sleep_for(std::chrono::milliseconds(*timeoutMs + 25));
            }
            server.handleTimeout();
            bool retransmitted = false;
            while ((n = server.pollOutgoing(srvPkt)) > 0) {
                retransmitted = true;
                client.feed(std::span(srvPkt).first(n));
            }
            EXPECT(retransmitted);
        }
    }
}

void testHandshakeGcmAndSrtpInterop() {
    TEST("dtls_handshake_gcm_and_srtp_interop");
    const auto srvId = EphemeralDtlsIdentity::generate();
    const auto cliId = EphemeralDtlsIdentity::generate();
    EXPECT(srvId.has_value() && cliId.has_value());
    if (!srvId || !cliId) return;

    auto server = DtlsTransport::createServer(*srvId, cliId->fingerprint);
    auto client = TestDtlsClient::create(
        *cliId, "SRTP_AEAD_AES_128_GCM:SRTP_AEAD_AES_256_GCM:SRTP_AES128_CM_SHA1_80");
    EXPECT(server != nullptr && client.has_value());
    if (!server || !client) return;

    pumpHandshake(*client, *server, false);
    EXPECT(server->state() == DtlsTransport::State::Established);
    const std::optional<SrtpKeyMaterial>& srvKeys = server->srtpKeys();
    EXPECT(srvKeys.has_value());
    const auto cliKeys = client->exportClientKeys();
    EXPECT(cliKeys.has_value());
    if (!srvKeys || !cliKeys) return;

    const SrtpKeyMaterial& sk = *srvKeys;
    EXPECT(sk.profile == SrtpProfile::Aes128Gcm);
    EXPECT(cliKeys->profile == SrtpProfile::Aes128Gcm);
    // Server outbound == Client inbound, and Server inbound == Client outbound.
    EXPECT(std::equal(sk.localOutbound.key.begin(),
                      sk.localOutbound.key.begin() +
                          static_cast<std::ptrdiff_t>(sk.localOutbound.keyLen),
                      cliKeys->remoteInbound.key.begin()));
    EXPECT(std::equal(sk.remoteInbound.salt.begin(),
                      sk.remoteInbound.salt.begin() +
                          static_cast<std::ptrdiff_t>(sk.remoteInbound.saltLen),
                      cliKeys->localOutbound.salt.begin()));

    // Verify SRTP protect (server) -> unprotect (client) end to end.
    auto sealer = SrtpSession::create(
        sk.profile, std::span(sk.localOutbound.key).first(sk.localOutbound.keyLen),
        std::span(sk.localOutbound.salt).first(sk.localOutbound.saltLen),
        SrtpSession::Direction::Protect);
    auto opener = SrtpSession::create(
        cliKeys->profile,
        std::span(cliKeys->remoteInbound.key).first(cliKeys->remoteInbound.keyLen),
        std::span(cliKeys->remoteInbound.salt).first(cliKeys->remoteInbound.saltLen),
        SrtpSession::Direction::Unprotect);
    EXPECT(sealer != nullptr && opener != nullptr);
    if (!sealer || !opener) return;

    std::array<uint8_t, 64> pkt = {0x80, 96, 0, 1, 0, 0, 0, 90, 0x11, 0x22, 0x33, 0x44, 0x65, 0xAA};
    const size_t sealed = sealer->protectRtp(pkt, 14);
    EXPECT_EQ(sealed, size_t{30});
    const size_t opened = opener->unprotectRtp(pkt, sealed);
    EXPECT_EQ(opened, size_t{14});
    EXPECT_EQ(pkt[12], uint8_t{0x65});
    EXPECT_EQ(pkt[13], uint8_t{0xAA});

    // Post-handshake close_notify from client moves server to Closed.
    const int sd = SSL_shutdown(client->ssl.get());
    EXPECT(sd >= 0);
    const auto alerts = client->drainDatagrams();
    EXPECT(!alerts.empty());
    for (const auto& alert : alerts) server->feed(alert);
    EXPECT(server->state() == DtlsTransport::State::Closed);
}

void testAesCmFallbackAndRetransmit() {
    TEST("dtls_aes_cm_fallback_and_retransmit_recovery");
    const auto srvId = EphemeralDtlsIdentity::generate();
    const auto cliId = EphemeralDtlsIdentity::generate();
    EXPECT(srvId.has_value() && cliId.has_value());
    if (!srvId || !cliId) return;

    auto server = DtlsTransport::createServer(*srvId, cliId->fingerprint);
    auto client = TestDtlsClient::create(*cliId, "SRTP_AES128_CM_SHA1_80");
    EXPECT(server != nullptr && client.has_value());
    if (!server || !client) return;

    pumpHandshake(*client, *server, true);
    EXPECT(server->state() == DtlsTransport::State::Established);
    EXPECT(server->srtpKeys().has_value());
    if (const auto& keys = server->srtpKeys()) {
        EXPECT(keys->profile == SrtpProfile::Aes128CmSha1_80);
    }
}

void testFingerprintMismatchFailsStart() {
    TEST("dtls_fingerprint_mismatch_fails_and_exports_no_keys");
    const auto srvId = EphemeralDtlsIdentity::generate();
    const auto cliId = EphemeralDtlsIdentity::generate();
    EXPECT(srvId.has_value() && cliId.has_value());
    if (!srvId || !cliId) return;

    Fingerprint wrong = cliId->fingerprint;
    wrong[0] ^= 0x01U; // flip one bit of peer SDP fingerprint
    auto server = DtlsTransport::createServer(*srvId, wrong);
    auto client = TestDtlsClient::create(*cliId, "SRTP_AEAD_AES_128_GCM");
    EXPECT(server != nullptr && client.has_value());
    if (!server || !client) return;

    pumpHandshake(*client, *server, false);
    EXPECT(server->state() == DtlsTransport::State::Failed);
    EXPECT(!server->srtpKeys().has_value());
}

} // namespace

int main() {
    return satellite::test::runMain("test_dtls_transport", [] {
        testHandshakeGcmAndSrtpInterop();
        testAesCmFallbackAndRetransmit();
        testFingerprintMismatchFailsStart();
    });
}
