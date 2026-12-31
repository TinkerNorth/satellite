// SPDX-License-Identifier: LGPL-3.0-or-later

// Self-signed TLS cert generation (OpenSSL 3.0+). With no CA on a LAN we
// generate a self-signed pair on first run and persist it beside the config
// file for a stable identity.
#include "tls.h"
#include "core/config_io.h"
#include "core/file_util.h"
#include "core/hex.h"
#include "net/atomic_file.h"
#include "net/x509_self_signed.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/pem.h>

#include <cstdio>
#include <filesystem>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

// Whether OpenSSL can serve with the two: both are whole, and they belong together.
bool isUsablePair(const std::filesystem::path& certPath, const std::filesystem::path& keyPath) {
    using namespace satellite::net;
    std::string certPem;
    std::string keyPem;
    if (!satellite::readFileBytes(certPath, certPem) ||
        !satellite::readFileBytes(keyPath, keyPem)) {
        return false;
    }
    const BioHandle certBio(BIO_new_mem_buf(certPem.data(), static_cast<int>(certPem.size())));
    const BioHandle keyBio(BIO_new_mem_buf(keyPem.data(), static_cast<int>(keyPem.size())));
    const X509Handle cert(PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));
    const KeyHandle key(PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr));
    OPENSSL_cleanse(keyPem.data(), keyPem.size());
    const bool isUsable = cert && key && X509_check_private_key(cert.get(), key.get()) == 1;
    ERR_clear_error(); // what the two were not is no news to the next caller
    return isUsable;
}

std::string bioToString(BIO* bio) {
    if (bio == nullptr) return {};
    char* ptr = nullptr;
    const long len = BIO_get_mem_data(bio, &ptr);
    return (ptr != nullptr && len > 0) ? std::string(ptr, static_cast<size_t>(len)) : std::string{};
}

// Generate a 2048-bit RSA self-signed certificate valid for 10 years and
// write the cert + private key atomically as PEM files.
bool generateSelfSigned(const std::filesystem::path& certPath,
                        const std::filesystem::path& keyPath) {
    auto generated = satellite::net::generateSelfSignedX509(
        satellite::net::SelfSignedKeyKind::Rsa2048, "satellite", 3650L);
    if (!generated) return false;

    satellite::net::BioHandle certBio(BIO_new(BIO_s_mem()));
    satellite::net::BioHandle keyBio(BIO_new(BIO_s_mem()));
    if (!certBio || !keyBio || PEM_write_bio_X509(certBio.get(), generated->cert.get()) != 1 ||
        PEM_write_bio_PrivateKey(keyBio.get(), generated->key.get(), nullptr, nullptr, 0, nullptr,
                                 nullptr) != 1) {
        return false;
    }

    const std::string certPem = bioToString(certBio.get());
    std::string keyPem = bioToString(keyBio.get());
    const bool ok = !certPem.empty() && !keyPem.empty() &&
                    satellite::atomicWriteFilePath(certPath, certPem, false) &&
                    satellite::atomicWriteFilePath(keyPath, keyPem, true);
    if (!keyPem.empty()) OPENSSL_cleanse(keyPem.data(), keyPem.size());
    return ok;
}

} // namespace

bool ensureServerCert(std::string& certPath, std::string& keyPath) {
    const std::filesystem::path dir = configFolder();
    const std::filesystem::path cert = dir / "server-cert.pem";
    const std::filesystem::path key = dir / "server-key.pem";
    certPath = satellite::utf8FromPath(cert);
    keyPath = satellite::utf8FromPath(key);

    return isUsablePair(cert, key) || generateSelfSigned(cert, key);
}

bool isSafeNormalizedDir(const std::filesystem::path& dir) {
    if (dir.empty()) return false;
    if (dir.native().find(std::filesystem::path::value_type{}) != std::string::npos) return false;
    const std::filesystem::path norm = dir.lexically_normal();
    for (const auto& part : norm) {
        if (part == "..") return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(norm, ec);
}

FILE* openServerCertReadOnly(const std::filesystem::path& dir) {
    if (!isSafeNormalizedDir(dir)) return nullptr;
    const std::filesystem::path normDir = dir.lexically_normal();
#ifdef _WIN32
    const std::filesystem::path full = normDir / "server-cert.pem";
    if (full.parent_path() != normDir || full.filename() != "server-cert.pem") return nullptr;
    FILE* f = nullptr;
    return (_wfopen_s(&f, full.c_str(), L"rb") == 0) ? f : nullptr;
#else
    const int dirFd = ::open(normDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return nullptr;
    const int fd = ::openat(dirFd, "server-cert.pem", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ::close(dirFd);
    if (fd < 0) return nullptr;
    FILE* f = ::fdopen(fd, "rb");
    if (f == nullptr) ::close(fd);
    return f;
#endif
}

std::string serverCertSha256Hex() {
    FILE* f = openServerCertReadOnly(configFolder());
    if (f == nullptr) return {};
    X509* cert = PEM_read_X509(f, nullptr, nullptr, nullptr);
    (void)std::fclose(f);
    if (cert == nullptr) return {};
    unsigned char digest[32] = {};
    unsigned int digestLen = 0U;
    const bool ok = X509_digest(cert, EVP_sha256(), digest, &digestLen) == 1 && digestLen == 32U;
    X509_free(cert);
    return ok ? hexEncode(digest, 32U) : std::string{};
}
