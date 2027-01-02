// SPDX-License-Identifier: LGPL-3.0-or-later

// Completely isolated GameStream trust store (gamestream_paired.json + isolated
// server X.509 identity). Never shares certificates, keys, or trust decisions
// with Satellite's native Protocol 7 mTLS store.
#pragma once

#include "core/file_notice.h"
#include "core/tracked_mutex.h"
#include "gamestream/gs_types.h"
#include "net/own_files.h"
#include "net/tls.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::gamestream {

struct PairedClient {
    std::string uuid;
    std::string name;
    std::string certPem;
    std::string certFingerprintSha256; // 64-char lowercase hex
    uint32_t permissions = PERM_VIEW_ONLY;
    int64_t pairedAtUnixSec = 0;
    bool isPrimary = false;
};

// ── Clean-room OpenSSL X.509 / RSA / SHA-256 helpers (OpenSSL 3.x & 4.x) ─────
bool isValidX509Pem(std::string_view certPem);
std::optional<std::vector<uint8_t>> certSignatureBytes(std::string_view certPem);
std::optional<std::vector<uint8_t>> signRsaSha256(std::string_view keyPem,
                                                  std::span<const uint8_t> data);
bool verifyRsaSha256(std::string_view certPem, std::span<const uint8_t> data,
                     std::span<const uint8_t> signature);
std::array<uint8_t, 32> sha256Bytes(std::span<const uint8_t> data);
std::optional<std::vector<uint8_t>> aes128EcbEncrypt(const std::array<uint8_t, 16>& key,
                                                     std::span<const uint8_t> plaintext);
std::optional<std::vector<uint8_t>> aes128EcbDecrypt(const std::array<uint8_t, 16>& key,
                                                     std::span<const uint8_t> ciphertext);
std::string toHexUpper(std::span<const uint8_t> data);
std::string toHexLower(std::span<const uint8_t> data);
std::optional<std::vector<uint8_t>> fromHex(std::string_view hex);

// ── Isolated Trust Store ─────────────────────────────────────────────────────
// Owns `gamestream_paired.json` and the isolated GameStream server cert/key in
// its own directory (or in-memory when `storageDir` is empty for unit tests).
class GameStreamTrustStore {
  public:
    explicit GameStreamTrustStore(std::filesystem::path storageDir = {});

    // Loads or generates the isolated server RSA-2048 certificate and loads
    // `gamestream_paired.json` if present. False while one of them cannot be read: with others,
    // every client would take this PC for a stranger, and the next one to pair would own it.
    bool initialize();

    // What whoever sits at the PC has to know of these files.
    std::optional<FileNotice> notice() const;

    // Returns the isolated server certificate/key PEM pair.
    net::CertificateWithKey serverIdentity() const;

    // Registers a newly paired client. The first paired client automatically
    // receives PERM_ALL; every subsequent client defaults to PERM_VIEW_ONLY
    // unless `explicitPermissions` is provided. Nothing changes, here and in the next two, where
    // the file cannot have it too.
    std::optional<PairedClient> addOrUpdateClient(std::string uuid, std::string name,
                                                  std::string certPem,
                                                  std::optional<uint32_t> explicitPermissions = {});

    bool removeClient(std::string_view uuid);
    bool setClientPermissions(std::string_view uuid, uint32_t permissions);

    std::optional<PairedClient> findByUuid(std::string_view uuid) const;
    std::optional<PairedClient> findByFingerprint(std::string_view fingerprintHex) const;
    std::optional<PairedClient> findByCertPem(std::string_view certPem) const;
    std::vector<PairedClient> listClients() const;
    size_t clientCount() const;

  private:
    bool loadIdentityLocked();
    bool loadClientsLocked();
    std::vector<PairedClient> clientsToChangeLocked();
    bool keepLocked(std::vector<PairedClient> clients);

    const std::filesystem::path storageDir_;
    mutable TrackedMutex mutex_{"gamestream.trustStore"};
    std::optional<OwnFiles> pairings_; // none in memory
    net::CertificateWithKey serverIdentity_;
    std::vector<PairedClient> clients_;
    bool isLoaded_ = false;
    std::optional<FileNotice> lostNotice_;
    std::optional<FileNotice> notice_;
};

} // namespace satellite::gamestream
