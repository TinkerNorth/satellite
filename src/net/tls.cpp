// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/tls.h"

#include "core/hex.h"
#include "net/openssl_handles.h"
#include "net/own_files.h"
#include "net/x509_self_signed.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/pem.h>

#include <utility>

namespace satellite::net {

namespace {

constexpr long VALID_DAYS = 3650L;

BioHandle reading(std::string_view pem) {
    return BioHandle(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
}

X509Handle certificateIn(std::string_view pem) {
    const BioHandle bio = reading(pem);
    return X509Handle(bio ? PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr) : nullptr);
}

// Whether OpenSSL can serve with the two: both are whole, and they belong together.
bool isUsable(const OwnFiles::Contents& certAndKey) {
    const X509Handle cert = certificateIn(certAndKey[0].view());
    const BioHandle bio = reading(certAndKey[1].view());
    const KeyHandle key(bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr)
                            : nullptr);
    const bool isPair = cert && key && X509_check_private_key(cert.get(), key.get()) == 1;
    ERR_clear_error(); // what the two were not is no news to the next caller
    return isPair;
}

std::string textOf(BIO* bio) {
    char* text = nullptr;
    const long size = BIO_get_mem_data(bio, &text);
    return text != nullptr && size > 0 ? std::string(text, static_cast<size_t>(size))
                                       : std::string();
}

// Extracts private key bytes straight into a self-wiping SecretText and wipes
// OpenSSL's internal BIO_s_mem() buffer before BIO_free() releases it.
SecretText secretTextOfAndWipe(BIO* bio) {
    char* text = nullptr;
    const long size = BIO_get_mem_data(bio, &text);
    if (text == nullptr || size <= 0) return {};
    SecretText out(text, static_cast<size_t>(size));
    secureWipe(text, static_cast<size_t>(size));
    return out;
}

} // namespace

std::optional<CertificateWithKey> makeCertificate(std::string_view commonName) {
    const auto made = generateSelfSignedX509(SelfSignedKeyKind::Rsa2048, commonName, VALID_DAYS);
    const BioHandle cert(BIO_new(BIO_s_mem()));
    const BioHandle key(BIO_new(BIO_s_mem()));
    if (!made || !cert || !key || PEM_write_bio_X509(cert.get(), made->cert.get()) != 1 ||
        PEM_write_bio_PrivateKey(key.get(), made->key.get(), nullptr, nullptr, 0, nullptr,
                                 nullptr) != 1) {
        return std::nullopt;
    }
    CertificateWithKey out{textOf(cert.get()), secretTextOfAndWipe(key.get())};
    if (out.certPem.empty() || out.keyPem.empty()) return std::nullopt;
    return out;
}

OwnCertificate ownCertificate(const std::filesystem::path& folder, const std::string& name,
                              std::string_view commonName) {
    OwnFiles files(
        {{folder / (name + "-cert.pem"), /*isSecret=*/false}, {folder / (name + "-key.pem")}});
    OwnFiles::Found found = files.read(&isUsable);
    OwnCertificate out;
    out.keptAs = std::move(found.keptAs);
    if (!found.contents.empty()) {
        out.pair = CertificateWithKey{std::string(found.contents[0].view()),
                                      std::move(found.contents[1])};
        return out;
    }
    if (!files.isSettled()) return out;
    std::optional<CertificateWithKey> made = makeCertificate(commonName);
    if (!made || !files.save({SecretText(made->certPem), made->keyPem})) return out;
    out.pair = std::move(made);
    out.isNew = true;
    return out;
}

std::string certSha256Hex(std::string_view certPem) {
    const X509Handle cert = certificateIn(certPem);
    ERR_clear_error();
    unsigned char digest[32] = {};
    unsigned int size = 0U;
    if (!cert || X509_digest(cert.get(), EVP_sha256(), digest, &size) != 1 || size != 32U) {
        return {};
    }
    return hexEncode(digest, size);
}

} // namespace satellite::net
