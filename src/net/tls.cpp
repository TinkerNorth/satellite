// SPDX-License-Identifier: LGPL-3.0-or-later

// Self-signed TLS cert generation (OpenSSL 3.0+). With no CA on a LAN we
// generate a self-signed pair on first run and persist it beside the config
// file for a stable identity.
#include "tls.h"
#include "config.h" // configPath()
#include "core/hex.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>

#ifndef _WIN32
#include "created_file.h" // platform/posix

#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

constexpr int CERT_MODE = 0644;
constexpr int KEY_MODE = 0600; // the private key is the owner's alone

#ifdef _WIN32
// On Windows the file takes the ACL it inherits from the per-user config
// directory, so there is no mode to give it.
FILE* openWrite(const char* path, int /*mode*/) {
#ifdef _MSC_VER
    FILE* f = nullptr;
    return (fopen_s(&f, path, "wb") == 0) ? f : nullptr;
#else
    return std::fopen(path, "wb");
#endif
}
#else
// The file carries `mode` from its creation, before the key is written.
FILE* openWrite(const char* path, int mode) {
    return satellite::posix::createFileForWrite(path, static_cast<mode_t>(mode));
}
#endif

// The cert/key live in the same directory as the config file.
std::string certDir() {
    std::string p = configPath();
    auto pos = p.find_last_of("/\\");
    return (pos != std::string::npos) ? p.substr(0, pos) : ".";
}

bool fileExists(const std::string& path) {
    std::ifstream f(path);
    return f.good();
}

// Generate a 2048-bit RSA self-signed certificate valid for 10 years and
// write the cert + private key as PEM files.
bool generateSelfSigned(const std::string& certPath, const std::string& keyPath) {
    EVP_PKEY* pkey = EVP_RSA_gen(2048);
    if (pkey == nullptr) return false;

    X509* x509 = X509_new();
    if (x509 == nullptr) {
        EVP_PKEY_free(pkey);
        return false;
    }

    bool ok = false;
    do {
        ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
        X509_set_version(x509, 2); // X.509 v3
        X509_gmtime_adj(X509_getm_notBefore(x509), 0);
        X509_gmtime_adj(X509_getm_notAfter(x509), 60L * 60 * 24 * 3650);
        if (X509_set_pubkey(x509, pkey) != 1) break;

        // A name of its own rather than the certificate's: OpenSSL 4 returns
        // the subject as const, and 3.x and 4.x both copy a name they are set.
        X509_NAME* name = X509_NAME_new();
        if (name == nullptr) break;
        const bool named = X509_NAME_add_entry_by_txt(
                               name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("satellite"), -1, -1, 0) == 1;
        const bool subjectSet = named && X509_set_subject_name(x509, name) == 1;
        const bool issuerSet = subjectSet && X509_set_issuer_name(x509, name) == 1; // self-signed
        X509_NAME_free(name);
        if (!issuerSet) break;
        if (X509_sign(x509, pkey, EVP_sha256()) == 0) break;

        FILE* cf = openWrite(certPath.c_str(), CERT_MODE);
        if (cf == nullptr) break;
        const int cwrote = PEM_write_X509(cf, x509);
        // A failed close is a write that may not have reached the disk.
        const bool cclosed = std::fclose(cf) == 0;
        if (cwrote != 1 || !cclosed) break;

        FILE* kf = openWrite(keyPath.c_str(), KEY_MODE);
        if (kf == nullptr) break;
        const int kwrote = PEM_write_PrivateKey(kf, pkey, nullptr, nullptr, 0, nullptr, nullptr);
        const bool kclosed = std::fclose(kf) == 0;
        if (kwrote != 1 || !kclosed) break;
        ok = true;
    } while (false);

    X509_free(x509);
    EVP_PKEY_free(pkey);
    return ok;
}

} // namespace

bool ensureServerCert(std::string& certPath, std::string& keyPath) {
    const std::string dir = certDir();
    certPath = dir + "/server-cert.pem";
    keyPath = dir + "/server-key.pem";

    if (fileExists(certPath) && fileExists(keyPath)) return true;
    return generateSelfSigned(certPath, keyPath);
}

bool isSafeNormalizedDir(const std::filesystem::path& dir) {
    if (dir.empty()) return false;
    const std::string raw = dir.string();
    if (raw.find('\0') != std::string::npos) return false;
    const std::filesystem::path norm = dir.lexically_normal();
    for (const auto& part : norm) {
        if (part == "..") return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(norm, ec);
}

FILE* openServerCertReadOnly(const std::string& dirStr) {
    const std::filesystem::path dir(dirStr);
    if (!isSafeNormalizedDir(dir)) return nullptr;
    const std::filesystem::path normDir = dir.lexically_normal();
#ifdef _WIN32
    const std::filesystem::path full = normDir / "server-cert.pem";
    if (full.parent_path() != normDir || full.filename() != "server-cert.pem") return nullptr;
#ifdef _MSC_VER
    FILE* f = nullptr;
    return (_wfopen_s(&f, full.c_str(), L"rb") == 0) ? f : nullptr;
#else
    return std::fopen(full.string().c_str(), "rb");
#endif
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
    FILE* f = openServerCertReadOnly(certDir());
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
