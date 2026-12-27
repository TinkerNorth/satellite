// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_trust_store.h"

#include "net/openssl_handles.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace satellite::gamestream {
namespace {

using net::BioHandle;
using net::KeyHandle;
using net::X509Handle;
using net::X509NameHandle;

X509Handle parseX509Pem(std::string_view certPem) {
    if (certPem.empty()) { return nullptr; }
    BioHandle bio(BIO_new_mem_buf(certPem.data(), static_cast<int>(certPem.size())));
    if (!bio) { return nullptr; }
    return X509Handle(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
}

KeyHandle parsePrivateKeyPem(std::string_view keyPem) {
    if (keyPem.empty()) { return nullptr; }
    BioHandle bio(BIO_new_mem_buf(keyPem.data(), static_cast<int>(keyPem.size())));
    if (!bio) { return nullptr; }
    return KeyHandle(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
}

std::string bioToString(BIO* bio) {
    if (bio == nullptr) { return {}; }
    char* ptr = nullptr;
    const long len = BIO_get_mem_data(bio, &ptr);
    if (ptr == nullptr || len <= 0) { return {}; }
    return {ptr, static_cast<size_t>(len)};
}

std::string readFileText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) { return {}; }
    return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

bool writeFileAtomic(const std::filesystem::path& path, std::string_view content,
                     bool ownerOnlyMode) {
    std::error_code ec;
    if (path.has_parent_path()) { std::filesystem::create_directories(path.parent_path(), ec); }
    const std::filesystem::path tmp = path.string() + ".tmp";
#ifdef _WIN32
    (void)ownerOnlyMode;
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.good()) { return false; }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out.good()) { return false; }
    out.close();
    if (::MoveFileExW(tmp.c_str(), path.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#else
    const mode_t mode = ownerOnlyMode ? 0600 : 0644;
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) { return false; }
    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n <= 0) {
            ::close(fd);
            std::filesystem::remove(tmp, ec);
            return false;
        }
        written += static_cast<size_t>(n);
    }
    ::fchmod(fd, mode);
    if (::close(fd) != 0) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#endif
}

std::string toHexImpl(std::span<const uint8_t> data, const char* digits) {
    std::string out;
    out.resize(data.size() * 2U);
    for (size_t i = 0; i < data.size(); ++i) {
        const unsigned byte = data[i];
        out[i * 2U] = digits[(byte >> 4U) & 0x0FU];
        out[(i * 2U) + 1U] = digits[byte & 0x0FU];
    }
    return out;
}

int hexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return 10 + (c - 'a'); }
    if (c >= 'A' && c <= 'F') { return 10 + (c - 'A'); }
    return -1;
}

int64_t nowUnixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::string toHexUpper(std::span<const uint8_t> data) {
    return toHexImpl(data, "0123456789ABCDEF");
}

std::string toHexLower(std::span<const uint8_t> data) {
    return toHexImpl(data, "0123456789abcdef");
}

std::optional<std::vector<uint8_t>> fromHex(std::string_view hex) {
    if ((hex.size() & 1U) != 0U) { return std::nullopt; }
    std::vector<uint8_t> out(hex.size() / 2U);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = hexNibble(hex[i * 2U]);
        const int lo = hexNibble(hex[(i * 2U) + 1U]);
        if (hi < 0 || lo < 0) { return std::nullopt; }
        out[i] =
            static_cast<uint8_t>((static_cast<unsigned>(hi) << 4U) | static_cast<unsigned>(lo));
    }
    return out;
}

std::array<uint8_t, 32> sha256Bytes(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> digest{};
    unsigned int outLen = 0;
    EVP_Digest(data.data(), data.size(), digest.data(), &outLen, EVP_sha256(), nullptr);
    return digest;
}

std::optional<ServerIdentityPem> generateSelfSignedRsa2048(std::string_view commonName) {
    KeyHandle pkey(EVP_RSA_gen(2048));
    if (!pkey) { return std::nullopt; }

    X509Handle x509(X509_new());
    if (!x509) { return std::nullopt; }

    ASN1_INTEGER_set(X509_get_serialNumber(x509.get()), 1);
    X509_set_version(x509.get(), 2);
    X509_gmtime_adj(X509_getm_notBefore(x509.get()), 0);
    X509_gmtime_adj(X509_getm_notAfter(x509.get()), 60L * 60 * 24 * 3650);
    if (X509_set_pubkey(x509.get(), pkey.get()) != 1) { return std::nullopt; }

    X509NameHandle name(X509_NAME_new());
    if (!name) { return std::nullopt; }
    const std::string cn = commonName.empty() ? "Satellite-GameStream" : std::string(commonName);
    if (X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1,
                                   0) != 1) {
        return std::nullopt;
    }
    if (X509_set_subject_name(x509.get(), name.get()) != 1 ||
        X509_set_issuer_name(x509.get(), name.get()) != 1) {
        return std::nullopt;
    }
    if (X509_sign(x509.get(), pkey.get(), EVP_sha256()) == 0) { return std::nullopt; }

    BioHandle certBio(BIO_new(BIO_s_mem()));
    BioHandle keyBio(BIO_new(BIO_s_mem()));
    if (!certBio || !keyBio) { return std::nullopt; }
    if (PEM_write_bio_X509(certBio.get(), x509.get()) != 1) { return std::nullopt; }
    if (PEM_write_bio_PrivateKey(keyBio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) !=
        1) {
        return std::nullopt;
    }

    ServerIdentityPem id;
    id.certPem = bioToString(certBio.get());
    id.keyPem = bioToString(keyBio.get());
    if (id.certPem.empty() || id.keyPem.empty()) { return std::nullopt; }
    return id;
}

bool isValidX509Pem(std::string_view certPem) {
    X509Handle x509 = parseX509Pem(certPem);
    if (!x509) { return false; }
    KeyHandle pub(X509_get_pubkey(x509.get()));
    return pub != nullptr;
}

std::optional<std::string> certFingerprintSha256Hex(std::string_view certPem) {
    X509Handle x509 = parseX509Pem(certPem);
    if (!x509) { return std::nullopt; }
    std::array<uint8_t, 32> digest{};
    unsigned int len = 0;
    if (X509_digest(x509.get(), EVP_sha256(), digest.data(), &len) != 1 || len != 32U) {
        return std::nullopt;
    }
    return toHexLower(digest);
}

std::optional<std::vector<uint8_t>> certSignatureBytes(std::string_view certPem) {
    X509Handle x509 = parseX509Pem(certPem);
    if (!x509) { return std::nullopt; }
    const ASN1_BIT_STRING* sig = nullptr;
    const X509_ALGOR* alg = nullptr;
    X509_get0_signature(&sig, &alg, x509.get());
    if (sig == nullptr) { return std::nullopt; }
    const auto span = net::contentOf(sig);
    if (span.empty()) { return std::nullopt; }
    return std::vector<uint8_t>(span.begin(), span.end());
}

std::optional<std::vector<uint8_t>> signRsaSha256(std::string_view keyPem,
                                                  std::span<const uint8_t> data) {
    KeyHandle pkey = parsePrivateKeyPem(keyPem);
    if (!pkey) { return std::nullopt; }
    net::OpensslHandle<EVP_MD_CTX, EVP_MD_CTX_free> ctx(EVP_MD_CTX_new());
    if (!ctx) { return std::nullopt; }
    if (EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) != 1) {
        return std::nullopt;
    }
    if (EVP_DigestSignUpdate(ctx.get(), data.data(), data.size()) != 1) { return std::nullopt; }
    size_t sigLen = 0;
    if (EVP_DigestSignFinal(ctx.get(), nullptr, &sigLen) != 1 || sigLen == 0U) {
        return std::nullopt;
    }
    std::vector<uint8_t> sig(sigLen);
    if (EVP_DigestSignFinal(ctx.get(), sig.data(), &sigLen) != 1) { return std::nullopt; }
    sig.resize(sigLen);
    return sig;
}

bool verifyRsaSha256(std::string_view certPem, std::span<const uint8_t> data,
                     std::span<const uint8_t> signature) {
    if (signature.empty()) { return false; }
    X509Handle x509 = parseX509Pem(certPem);
    if (!x509) { return false; }
    KeyHandle pkey(X509_get_pubkey(x509.get()));
    if (!pkey) { return false; }
    net::OpensslHandle<EVP_MD_CTX, EVP_MD_CTX_free> ctx(EVP_MD_CTX_new());
    if (!ctx) { return false; }
    if (EVP_DigestVerifyInit(ctx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) != 1) {
        return false;
    }
    if (EVP_DigestVerifyUpdate(ctx.get(), data.data(), data.size()) != 1) { return false; }
    return EVP_DigestVerifyFinal(ctx.get(), signature.data(), signature.size()) == 1;
}

std::optional<std::vector<uint8_t>> aes128EcbEncrypt(const std::array<uint8_t, 16>& key,
                                                     std::span<const uint8_t> plaintext) {
    if (plaintext.empty() || (plaintext.size() % 16U) != 0U) { return std::nullopt; }
    net::OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) { return std::nullopt; }
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr) != 1 ||
        EVP_CIPHER_CTX_set_padding(ctx.get(), 0) != 1) {
        return std::nullopt;
    }
    std::vector<uint8_t> out(plaintext.size());
    int out1 = 0;
    int out2 = 0;
    if (EVP_EncryptUpdate(ctx.get(), out.data(), &out1, plaintext.data(),
                          static_cast<int>(plaintext.size())) != 1 ||
        EVP_EncryptFinal_ex(ctx.get(), out.data() + out1, &out2) != 1) {
        return std::nullopt;
    }
    out.resize(static_cast<size_t>(out1) + static_cast<size_t>(out2));
    return out;
}

std::optional<std::vector<uint8_t>> aes128EcbDecrypt(const std::array<uint8_t, 16>& key,
                                                     std::span<const uint8_t> ciphertext) {
    if (ciphertext.empty() || (ciphertext.size() % 16U) != 0U) { return std::nullopt; }
    net::OpensslHandle<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) { return std::nullopt; }
    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr) != 1 ||
        EVP_CIPHER_CTX_set_padding(ctx.get(), 0) != 1) {
        return std::nullopt;
    }
    std::vector<uint8_t> out(ciphertext.size());
    int out1 = 0;
    int out2 = 0;
    if (EVP_DecryptUpdate(ctx.get(), out.data(), &out1, ciphertext.data(),
                          static_cast<int>(ciphertext.size())) != 1 ||
        EVP_DecryptFinal_ex(ctx.get(), out.data() + out1, &out2) != 1) {
        return std::nullopt;
    }
    out.resize(static_cast<size_t>(out1) + static_cast<size_t>(out2));
    return out;
}

// ── GameStreamTrustStore ─────────────────────────────────────────────────────
GameStreamTrustStore::GameStreamTrustStore(std::filesystem::path storageDir)
    : storageDir_(std::move(storageDir)) {}

std::filesystem::path GameStreamTrustStore::pairedJsonPath() const {
    return storageDir_.empty() ? std::filesystem::path{} : (storageDir_ / "gamestream_paired.json");
}

std::filesystem::path GameStreamTrustStore::serverCertPath() const {
    return storageDir_.empty() ? std::filesystem::path{}
                               : (storageDir_ / "gamestream-server-cert.pem");
}

std::filesystem::path GameStreamTrustStore::serverKeyPath() const {
    return storageDir_.empty() ? std::filesystem::path{}
                               : (storageDir_ / "gamestream-server-key.pem");
}

bool GameStreamTrustStore::initialize() {
    std::lock_guard<TrackedMutex> lock(mutex_);
    if (!ensureServerCertLocked()) { return false; }
    return loadLocked();
}

ServerIdentityPem GameStreamTrustStore::serverIdentity() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return serverIdentity_;
}

bool GameStreamTrustStore::ensureServerCertLocked() {
    if (!serverIdentity_.certPem.empty() && !serverIdentity_.keyPem.empty()) { return true; }
    if (!storageDir_.empty()) {
        std::string cert = readFileText(serverCertPath());
        std::string key = readFileText(serverKeyPath());
        if (!cert.empty() && !key.empty() && isValidX509Pem(cert)) {
            serverIdentity_.certPem = std::move(cert);
            serverIdentity_.keyPem = std::move(key);
            return true;
        }
    }
    auto generated = generateSelfSignedRsa2048("Satellite-GameStream");
    if (!generated) { return false; }
    serverIdentity_ = std::move(*generated);
    if (!storageDir_.empty()) {
        if (!writeFileAtomic(serverCertPath(), serverIdentity_.certPem, false) ||
            !writeFileAtomic(serverKeyPath(), serverIdentity_.keyPem, true)) {
            return false;
        }
    }
    return true;
}

bool GameStreamTrustStore::loadLocked() {
    if (storageDir_.empty()) { return true; }
    const auto path = pairedJsonPath();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) { return true; }

    const std::string text = readFileText(path);
    if (text.empty()) { return true; }
    try {
        const auto root = nlohmann::json::parse(text);
        if (!root.is_object() || !root.contains("clients") || !root["clients"].is_array()) {
            return false;
        }
        std::vector<PairedClient> loaded;
        for (const auto& entry : root["clients"]) {
            if (!entry.is_object()) { continue; }
            PairedClient c;
            c.uuid = entry.value("uuid", "");
            c.name = entry.value("name", "");
            c.certPem = entry.value("certPem", "");
            c.permissions = entry.value("permissions", PERM_VIEW_ONLY);
            c.pairedAtUnixSec = entry.value("pairedAtUnixSec", int64_t{0});
            c.isPrimary = entry.value("isPrimary", false);
            if (c.uuid.empty() || c.certPem.empty()) { continue; }
            auto fp = certFingerprintSha256Hex(c.certPem);
            if (!fp) { continue; }
            c.certFingerprintSha256 = *fp;
            loaded.push_back(std::move(c));
        }
        clients_ = std::move(loaded);
        return true;
    } catch (...) { return false; }
}

bool GameStreamTrustStore::saveLocked() const {
    if (storageDir_.empty()) { return true; }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : clients_) {
        arr.push_back(nlohmann::json{
            {"uuid", c.uuid},
            {"name", c.name},
            {"certPem", c.certPem},
            {"certFingerprintSha256", c.certFingerprintSha256},
            {"permissions", c.permissions},
            {"pairedAtUnixSec", c.pairedAtUnixSec},
            {"isPrimary", c.isPrimary},
        });
    }
    const nlohmann::json root{
        {"schemaVersion", 1},
        {"isolatedStore", "gamestream"},
        {"clients", std::move(arr)},
    };
    return writeFileAtomic(pairedJsonPath(), root.dump(2), true);
}

std::optional<PairedClient>
GameStreamTrustStore::addOrUpdateClient(std::string uuid, std::string name, std::string certPem,
                                        std::optional<uint32_t> explicitPermissions) {
    if (uuid.empty() || !isValidX509Pem(certPem)) { return std::nullopt; }
    const auto fp = certFingerprintSha256Hex(certPem);
    if (!fp) { return std::nullopt; }

    std::lock_guard<TrackedMutex> lock(mutex_);
    for (auto& existing : clients_) {
        if (existing.uuid == uuid || existing.certFingerprintSha256 == *fp) {
            existing.uuid = std::move(uuid);
            if (!name.empty()) { existing.name = std::move(name); }
            existing.certPem = std::move(certPem);
            existing.certFingerprintSha256 = *fp;
            if (explicitPermissions.has_value()) { existing.permissions = *explicitPermissions; }
            existing.pairedAtUnixSec = nowUnixSeconds();
            if (!saveLocked()) { return std::nullopt; }
            return existing;
        }
    }

    const bool firstClient = clients_.empty();
    PairedClient client;
    client.uuid = std::move(uuid);
    client.name = name.empty() ? "Moonlight Client" : std::move(name);
    client.certPem = std::move(certPem);
    client.certFingerprintSha256 = *fp;
    client.isPrimary = firstClient;
    // Apollo security model: first paired client gets full permissions; every
    // subsequent client defaults to View Streams + List Apps only.
    client.permissions = explicitPermissions.value_or(firstClient ? PERM_ALL : PERM_VIEW_ONLY);
    client.pairedAtUnixSec = nowUnixSeconds();
    clients_.push_back(client);
    if (!saveLocked()) {
        clients_.pop_back();
        return std::nullopt;
    }
    return client;
}

bool GameStreamTrustStore::removeClient(std::string_view uuid) {
    std::lock_guard<TrackedMutex> lock(mutex_);
    const auto it = std::find_if(clients_.begin(), clients_.end(),
                                 [&](const PairedClient& c) { return c.uuid == uuid; });
    if (it == clients_.end()) { return false; }
    clients_.erase(it);
    return saveLocked();
}

bool GameStreamTrustStore::setClientPermissions(std::string_view uuid, uint32_t permissions) {
    std::lock_guard<TrackedMutex> lock(mutex_);
    for (auto& c : clients_) {
        if (c.uuid == uuid) {
            c.permissions = permissions;
            return saveLocked();
        }
    }
    return false;
}

std::optional<PairedClient> GameStreamTrustStore::findByUuid(std::string_view uuid) const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    for (const auto& c : clients_) {
        if (c.uuid == uuid) { return c; }
    }
    return std::nullopt;
}

std::optional<PairedClient>
GameStreamTrustStore::findByFingerprint(std::string_view fingerprintHex) const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    for (const auto& c : clients_) {
        if (c.certFingerprintSha256 == fingerprintHex) { return c; }
    }
    return std::nullopt;
}

std::optional<PairedClient> GameStreamTrustStore::findByCertPem(std::string_view certPem) const {
    const auto fp = certFingerprintSha256Hex(certPem);
    if (!fp) { return std::nullopt; }
    return findByFingerprint(*fp);
}

std::vector<PairedClient> GameStreamTrustStore::listClients() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return clients_;
}

size_t GameStreamTrustStore::clientCount() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return clients_.size();
}

} // namespace satellite::gamestream
