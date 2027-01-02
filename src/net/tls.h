// SPDX-License-Identifier: LGPL-3.0-or-later
// Satellite's own certificates: self-signed, for there is no CA on a LAN, and each with its key. A
// client pins the one it paired with and reports any other as a changed identity, so a new one is
// made only where there is none, or none any more that could be used.
#pragma once

#include "core/secret.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::net {

struct CertificateWithKey {
    std::string certPem;
    SecretText keyPem;
};

// 2048-bit RSA, valid for ten years. Nothing where OpenSSL cannot make one.
std::optional<CertificateWithKey> makeCertificate(std::string_view commonName);

struct OwnCertificate {
    // None while what is there cannot be read, or where a new one cannot be kept.
    std::optional<CertificateWithKey> pair;
    bool isNew = false;
    std::filesystem::path keptAs; // the first of the files that could not be used any more
};

// The certificate that lies in `folder` as `name`-cert.pem and -key.pem.
OwnCertificate ownCertificate(const std::filesystem::path& folder, const std::string& name,
                              std::string_view commonName);

// The lowercase SHA-256 fingerprint. Empty for what is no certificate.
std::string certSha256Hex(std::string_view certPem);

} // namespace satellite::net
