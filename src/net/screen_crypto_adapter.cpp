// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/screen_crypto_adapter.h"

#include "net/base64_util.h"
#include "net/dtls_transport.h"
#include "net/media_crypto.h"

#include <sodium.h>

#include <array>
#include <utility>

namespace satellite::net {

namespace {

screen::DtlsTransportState toCoreState(DtlsTransport::State s) noexcept {
    switch (s) {
    case DtlsTransport::State::Handshaking:
        return screen::DtlsTransportState::Handshaking;
    case DtlsTransport::State::Established:
        return screen::DtlsTransportState::Established;
    case DtlsTransport::State::Closed:
        return screen::DtlsTransportState::Closed;
    case DtlsTransport::State::Failed:
        return screen::DtlsTransportState::Failed;
    }
    return screen::DtlsTransportState::Failed;
}

screen::SrtpProfile toCoreProfile(SrtpProfile p) noexcept {
    switch (p) {
    case SrtpProfile::Aes128Gcm:
        return screen::SrtpProfile::Aes128Gcm;
    case SrtpProfile::Aes256Gcm:
        return screen::SrtpProfile::Aes256Gcm;
    case SrtpProfile::Aes128CmSha1_80:
        return screen::SrtpProfile::Aes128CmSha1_80;
    }
    return screen::SrtpProfile::Aes128Gcm;
}

class OpenSslDtlsIdentity final : public screen::IScreenDtlsIdentity {
  public:
    explicit OpenSslDtlsIdentity(EphemeralDtlsIdentity id) : inner_(std::move(id)) {}
    const cast::Fingerprint& fingerprint() const noexcept override { return inner_.fingerprint; }
    const EphemeralDtlsIdentity& native() const noexcept { return inner_; }

  private:
    EphemeralDtlsIdentity inner_;
};

class OpenSslDtlsTransport final : public screen::IScreenDtlsTransport {
  public:
    explicit OpenSslDtlsTransport(std::unique_ptr<DtlsTransport> inner)
        : inner_(std::move(inner)) {}

    screen::DtlsTransportState state() const noexcept override {
        return toCoreState(inner_->state());
    }

    const std::optional<screen::SrtpKeyMaterial>& srtpKeys() const noexcept override {
        if (!cachedKeys_ && inner_->srtpKeys()) {
            const SrtpKeyMaterial& src = *inner_->srtpKeys();
            screen::SrtpKeyMaterial dst{};
            dst.profile = toCoreProfile(src.profile);
            dst.localOutbound.key = src.localOutbound.key;
            dst.localOutbound.keyLen = src.localOutbound.keyLen;
            dst.localOutbound.salt = src.localOutbound.salt;
            dst.localOutbound.saltLen = src.localOutbound.saltLen;
            dst.remoteInbound.key = src.remoteInbound.key;
            dst.remoteInbound.keyLen = src.remoteInbound.keyLen;
            dst.remoteInbound.salt = src.remoteInbound.salt;
            dst.remoteInbound.saltLen = src.remoteInbound.saltLen;
            cachedKeys_ = dst;
        }
        return cachedKeys_;
    }

    void feed(std::span<const uint8_t> datagram) override { inner_->feed(datagram); }
    std::optional<uint32_t> nextTimeoutMs() const noexcept override {
        return inner_->nextTimeoutMs();
    }
    void handleTimeout() override { inner_->handleTimeout(); }
    void shutdown() override { inner_->shutdown(); }
    size_t pollOutgoing(std::span<uint8_t> out) noexcept override {
        return inner_->pollOutgoing(out);
    }
    size_t readApplicationData(std::span<uint8_t> out) noexcept override {
        return inner_->readApplicationData(out);
    }
    bool writeApplicationData(std::span<const uint8_t> data) override {
        return inner_->writeApplicationData(data);
    }

  private:
    std::unique_ptr<DtlsTransport> inner_;
    mutable std::optional<screen::SrtpKeyMaterial> cachedKeys_;
};

} // namespace

void ScreenCryptoAdapter::randomBytes(uint8_t* dst, size_t len) noexcept {
    if (dst != nullptr && len > 0U) { randombytes_buf(dst, len); }
}

uint32_t ScreenCryptoAdapter::randomU32() noexcept { return randombytes_random(); }

std::string ScreenCryptoAdapter::randomIceToken(size_t length) {
    static constexpr char ALPHABET[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::array<uint8_t, 64> raw{};
    const size_t n = length < raw.size() ? length : raw.size();
    randombytes_buf(raw.data(), n);
    std::string out(n, 'A');
    for (size_t i = 0; i < n; ++i) { out[i] = ALPHABET[raw[i] % (sizeof(ALPHABET) - 1U)]; }
    return out;
}

void ScreenCryptoAdapter::secureZero(void* dst, size_t len) noexcept {
    if (dst != nullptr && len > 0U) { sodium_memzero(dst, len); }
}

screen::MediaKeyBytes ScreenCryptoAdapter::deriveMediaKey(const CryptoKey& pairingKey,
                                                          const screen::StreamSalt& streamSalt,
                                                          const screen::ViewerSalt& viewerSalt,
                                                          screen::MediaDirection direction,
                                                          uint32_t streamId) const noexcept {
    return screen::deriveMediaKey(pairingKey, streamSalt, viewerSalt, direction, streamId);
}

screen::ViewerTag
ScreenCryptoAdapter::viewerTag(const screen::ViewerSalt& viewerSalt) const noexcept {
    return screen::viewerTag(viewerSalt);
}

bool ScreenCryptoAdapter::aes256GcmAvailable() const noexcept {
    return screen::aes256GcmAvailable();
}

std::unique_ptr<screen::IScreenDtlsIdentity> ScreenCryptoAdapter::generateDtlsIdentity() {
    auto id = EphemeralDtlsIdentity::generate();
    if (!id) { return nullptr; }
    return std::make_unique<OpenSslDtlsIdentity>(std::move(*id));
}

std::unique_ptr<screen::IScreenDtlsTransport>
ScreenCryptoAdapter::createDtlsServer(const screen::IScreenDtlsIdentity& identity,
                                      const cast::Fingerprint& expectedRemoteFingerprint) {
    const auto* nativeId = dynamic_cast<const OpenSslDtlsIdentity*>(&identity);
    if (nativeId == nullptr) { return nullptr; }
    auto transport = DtlsTransport::createServer(nativeId->native(), expectedRemoteFingerprint);
    if (!transport) { return nullptr; }
    return std::make_unique<OpenSslDtlsTransport>(std::move(transport));
}

} // namespace satellite::net

namespace satellite::screen {

IScreenCryptoPort& defaultScreenCryptoPort() noexcept {
    static net::ScreenCryptoAdapter instance;
    return instance;
}

std::string encodeBase64DataUrl(std::string_view mimeType, std::string_view bytes,
                                size_t maxTotalBytes) {
    return satellite::encodeBase64DataUrl(mimeType, bytes, maxTotalBytes);
}

} // namespace satellite::screen
