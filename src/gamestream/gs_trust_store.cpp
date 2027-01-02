// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_trust_store.h"

#include "core/file_util.h"
#include "core/json.h"
#include "net/openssl_handles.h"
#include "net/sha256_util.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <sodium.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <system_error>
#include <utility>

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

int64_t nowUnixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::filesystem::path pairingsIn(const std::filesystem::path& storageDir) {
    return storageDir / "gamestream_paired.json";
}

// Nothing for a text that is no list of them. What is no client in it is left out.
std::optional<std::vector<PairedClient>> clientsIn(std::string_view text) {
    Json root;
    if (!jsonParse(text, root) || !root.is_object()) { return std::nullopt; }
    const auto entries = root.find("clients");
    if (entries == root.end() || !entries->is_array()) { return std::nullopt; }
    std::vector<PairedClient> clients;
    for (const Json& entry : *entries) {
        if (!entry.is_object()) { continue; }
        PairedClient c;
        c.uuid = jsonStr(entry, "uuid");
        c.name = jsonStr(entry, "name");
        c.certPem = jsonStr(entry, "certPem");
        c.certFingerprintSha256 = net::certSha256Hex(c.certPem);
        int64_t permissions = PERM_VIEW_ONLY;
        jsonTryI64(entry, "permissions", permissions);
        c.permissions = static_cast<uint32_t>(permissions);
        jsonTryI64(entry, "pairedAtUnixSec", c.pairedAtUnixSec);
        c.isPrimary = jsonBool(entry, "isPrimary");
        if (c.uuid.empty() || c.certFingerprintSha256.empty()) { continue; }
        clients.push_back(std::move(c));
    }
    return clients;
}

std::string textOf(const std::vector<PairedClient>& clients) {
    JsonOut entries = JsonOut::array();
    for (const PairedClient& c : clients) {
        entries.push_back(JsonOut{
            {"uuid", c.uuid},
            {"name", c.name},
            {"certPem", c.certPem},
            {"certFingerprintSha256", c.certFingerprintSha256},
            {"permissions", c.permissions},
            {"pairedAtUnixSec", c.pairedAtUnixSec},
            {"isPrimary", c.isPrimary},
        });
    }
    return jsonDumpPretty(JsonOut{
        {"schemaVersion", 1}, {"isolatedStore", "gamestream"}, {"clients", std::move(entries)}});
}

} // namespace

std::string toHexLower(std::span<const uint8_t> data) {
    if (data.empty()) return {};
    std::string out(data.size() * 2U + 1U, '\0');
    sodium_bin2hex(out.data(), out.size(), data.data(), data.size());
    out.pop_back();
    return out;
}

std::string toHexUpper(std::span<const uint8_t> data) {
    std::string out = toHexLower(data);
    for (char& c : out) {
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

std::optional<std::vector<uint8_t>> fromHex(std::string_view hex) {
    if ((hex.size() & 1U) != 0U) { return std::nullopt; }
    std::vector<uint8_t> out(hex.size() / 2U);
    if (out.empty()) { return out; }
    size_t binLen = 0U;
    const char* hexEnd = nullptr;
    if (sodium_hex2bin(out.data(), out.size(), hex.data(), hex.size(), nullptr, &binLen, &hexEnd) !=
            0 ||
        binLen != out.size() || hexEnd != hex.data() + hex.size()) {
        return std::nullopt;
    }
    return out;
}

std::array<uint8_t, 32> sha256Bytes(std::span<const uint8_t> data) {
    return net::sha256Bytes(data);
}

bool isValidX509Pem(std::string_view certPem) {
    X509Handle x509 = parseX509Pem(certPem);
    if (!x509) { return false; }
    KeyHandle pub(X509_get_pubkey(x509.get()));
    return pub != nullptr;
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

std::optional<std::vector<uint8_t>> aes128EcbEncrypt(std::span<const uint8_t, 16> key,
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

std::optional<std::vector<uint8_t>> aes128EcbDecrypt(std::span<const uint8_t, 16> key,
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
    : storageDir_(std::move(storageDir)) {
    if (!storageDir_.empty()) {
        pairings_.emplace(std::vector<OwnFile>{{pairingsIn(storageDir_)}});
    }
}

bool GameStreamTrustStore::initialize() {
    std::lock_guard<TrackedMutex> lock(mutex_);
    if (isLoaded_) { return true; }
    isLoaded_ = loadClientsLocked() && loadIdentityLocked();
    if (isLoaded_) {
        notice_ = lostNotice_;
    } else {
        notice_ = FileNotice{FileTrouble::GameStreamUnread, utf8FromPath(storageDir_)};
    }
    return isLoaded_;
}

std::optional<FileNotice> GameStreamTrustStore::notice() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return notice_;
}

net::CertificateWithKey GameStreamTrustStore::serverIdentity() const {
    std::lock_guard<TrackedMutex> lock(mutex_);
    return serverIdentity_;
}

bool GameStreamTrustStore::loadIdentityLocked() {
    constexpr std::string_view COMMON_NAME = "Satellite-GameStream";
    net::OwnCertificate own;
    if (pairings_) {
        own = net::ownCertificate(storageDir_, "gamestream-server", COMMON_NAME);
    } else {
        own.pair = net::makeCertificate(COMMON_NAME);
    }
    if (!own.pair) { return false; }
    serverIdentity_ = std::move(*own.pair);
    // On a first start there is nobody yet who has to pair again.
    if (own.isNew && !clients_.empty()) {
        lostNotice_ = FileNotice{FileTrouble::GameStreamLost,
                                 utf8FromPath(own.keptAs.empty() ? storageDir_ : own.keptAs)};
    }
    return true;
}

bool GameStreamTrustStore::loadClientsLocked() {
    if (!pairings_) { return true; }
    std::error_code error; // which reading what should be there meets as well
    std::filesystem::create_directories(storageDir_, error);
    const OwnFiles::Found found = pairings_->read([](const OwnFiles::Contents& contents) {
        return clientsIn(contents.front().view()).has_value();
    });
    const bool isLost = found.contents.empty();
    if (isLost && !pairings_->isSettled()) { return false; }
    const std::vector<PairedClient> nobody;
    clients_ = isLost ? nobody : clientsIn(found.contents.front().view()).value_or(nobody);
    if (isLost && found.file == FileState::Damaged) {
        lostNotice_ = FileNotice{FileTrouble::GameStreamLost, utf8FromPath(found.keptAs)};
    }
    return true;
}

// A change goes on top of what the file has, where that could not be read before or somebody else
// has written it since.
std::vector<PairedClient> GameStreamTrustStore::clientsToChangeLocked() {
    if (pairings_ && !pairings_->isSettled()) { loadClientsLocked(); }
    return clients_;
}

// `clients` from now on, here and in the file, or in neither.
bool GameStreamTrustStore::keepLocked(std::vector<PairedClient> clients) {
    if (pairings_ && !pairings_->save({SecretText(textOf(clients))})) { return false; }
    clients_ = std::move(clients);
    return true;
}

std::optional<PairedClient>
GameStreamTrustStore::addOrUpdateClient(std::string uuid, std::string name, std::string certPem,
                                        std::optional<uint32_t> explicitPermissions) {
    if (uuid.empty() || !isValidX509Pem(certPem)) { return std::nullopt; }
    const std::string fingerprint = net::certSha256Hex(certPem);

    std::lock_guard<TrackedMutex> lock(mutex_);
    std::vector<PairedClient> next = clientsToChangeLocked();
    auto client = std::find_if(next.begin(), next.end(), [&](const PairedClient& c) {
        return c.uuid == uuid || c.certFingerprintSha256 == fingerprint;
    });
    if (client == next.end()) {
        // Apollo security model: first paired client gets full permissions; every
        // subsequent client defaults to View Streams + List Apps only.
        PairedClient added;
        added.name = "Moonlight Client";
        added.isPrimary = next.empty();
        added.permissions = added.isPrimary ? PERM_ALL : PERM_VIEW_ONLY;
        client = next.insert(next.end(), std::move(added));
    }
    client->uuid = std::move(uuid);
    if (!name.empty()) { client->name = std::move(name); }
    client->certPem = std::move(certPem);
    client->certFingerprintSha256 = fingerprint;
    client->permissions = explicitPermissions.value_or(client->permissions);
    client->pairedAtUnixSec = nowUnixSeconds();
    PairedClient out = *client;
    if (!keepLocked(std::move(next))) { return std::nullopt; }
    return out;
}

bool GameStreamTrustStore::removeClient(std::string_view uuid) {
    std::lock_guard<TrackedMutex> lock(mutex_);
    std::vector<PairedClient> next = clientsToChangeLocked();
    return std::erase_if(next, [&](const PairedClient& c) { return c.uuid == uuid; }) > 0 &&
           keepLocked(std::move(next));
}

bool GameStreamTrustStore::setClientPermissions(std::string_view uuid, uint32_t permissions) {
    std::lock_guard<TrackedMutex> lock(mutex_);
    std::vector<PairedClient> next = clientsToChangeLocked();
    const auto client = std::find_if(next.begin(), next.end(),
                                     [&](const PairedClient& c) { return c.uuid == uuid; });
    if (client == next.end()) { return false; }
    client->permissions = permissions;
    return keepLocked(std::move(next));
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
    const std::string fingerprint = net::certSha256Hex(certPem);
    if (fingerprint.empty()) { return std::nullopt; }
    return findByFingerprint(fingerprint);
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
