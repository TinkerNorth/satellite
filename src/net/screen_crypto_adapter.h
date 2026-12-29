// SPDX-License-Identifier: LGPL-3.0-or-later

// Concrete libsodium + OpenSSL DTLS implementation of core's IScreenCryptoPort.
#pragma once

#include "core/screen/screen_crypto_port.h"

namespace satellite::net {

class ScreenCryptoAdapter final : public screen::IScreenCryptoPort {
  public:
    void randomBytes(uint8_t* dst, size_t len) noexcept override;
    uint32_t randomU32() noexcept override;
    std::string randomIceToken(size_t length) override;
    void secureZero(void* dst, size_t len) noexcept override;

    screen::MediaKeyBytes deriveMediaKey(const CryptoKey& pairingKey,
                                         const screen::StreamSalt& streamSalt,
                                         const screen::ViewerSalt& viewerSalt,
                                         screen::MediaDirection direction,
                                         uint32_t streamId) const noexcept override;
    screen::ViewerTag viewerTag(const screen::ViewerSalt& viewerSalt) const noexcept override;
    bool aes256GcmAvailable() const noexcept override;

    std::unique_ptr<screen::IScreenDtlsIdentity> generateDtlsIdentity() override;
    std::unique_ptr<screen::IScreenDtlsTransport>
    createDtlsServer(const screen::IScreenDtlsIdentity& identity,
                     const cast::Fingerprint& expectedRemoteFingerprint) override;
};

} // namespace satellite::net
