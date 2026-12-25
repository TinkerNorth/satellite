// SPDX-License-Identifier: LGPL-3.0-or-later

// A Cast device's certificates, its proof and a revocation list, made on the spot and right
// in every part until a test changes one. The keys are made with them and kept nowhere.
#pragma once

#include "cast_test_support.h"

#include "core/cast/device_auth.h"
#include "core/cast/proto_wire.h"
#include "net/cast_certificates.h"
#include "net/cast_device_auth.h"
#include "net/openssl_handles.h"
#include "test_util.h"

#include <openssl/conf.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace satellite::cast::test {

inline constexpr int64_t HOUR = 3600;
inline constexpr int64_t DAY = 24 * HOUR;
inline constexpr int64_t YEAR = 365 * DAY;
inline constexpr int64_t NOW = 1'800'000'000; // in January 2027

using DigestKind = const EVP_MD* (*)();

inline net::KeyHandle makeKey(unsigned bits = 2048) {
    net::KeyHandle key(EVP_RSA_gen(bits));
    EXPECT(key != nullptr);
    return key;
}

// RSASSA-PKCS1-v1_5.
inline Bytes signedWith(EVP_PKEY* key, DigestKind digest, ByteView data) {
    const net::OpensslHandle<EVP_MD_CTX, EVP_MD_CTX_free> context(EVP_MD_CTX_new());
    auto size = static_cast<size_t>(EVP_PKEY_get_size(key));
    Bytes out(size);
    EXPECT(EVP_DigestSignInit(context.get(), nullptr, digest(), nullptr, key) == 1);
    EXPECT(EVP_DigestSign(context.get(), out.data(), &size, data.data(), data.size()) == 1);
    out.resize(size);
    return out;
}

// SHA-256 of a public key as a certificate holds it.
inline Bytes hashOfKey(EVP_PKEY* key) {
    unsigned char* encoded = nullptr;
    const int size = i2d_PUBKEY(key, &encoded);
    EXPECT(size > 0);
    Bytes hash(32);
    EXPECT(EVP_Digest(encoded, static_cast<size_t>(size), hash.data(), nullptr, EVP_sha256(),
                      nullptr) == 1);
    OPENSSL_free(encoded);
    return hash;
}

struct Recipe {
    std::string name; // its common name; no name at all when empty
    Validity dates;
    std::map<int, std::string> extensions; // by NID, as openssl.cnf has them
    uint64_t serial = 1;
    DigestKind digest = EVP_sha256;
};

inline void nameIt(X509* certificate, const std::string& subject, const std::string& issuer) {
    using NameHandle = net::OpensslHandle<X509_NAME, X509_NAME_free>;
    const auto named = [](const std::string& text) {
        NameHandle name(X509_NAME_new());
        const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
        EXPECT(text.empty() ||
               X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_UTF8, bytes,
                                          static_cast<int>(text.size()), -1, 0) == 1);
        return name;
    };
    EXPECT(X509_set_subject_name(certificate, named(subject).get()) == 1);
    EXPECT(X509_set_issuer_name(certificate, named(issuer).get()) == 1);
}

// A certificate for `key`, signed by `issuerKey`, as DER.
inline Bytes issue(const Recipe& recipe, EVP_PKEY* key, const std::string& issuer,
                   EVP_PKEY* issuerKey) {
    const net::X509Handle out(X509_new());
    X509* certificate = out.get();
    EXPECT(X509_set_version(certificate, 2) == 1); // X.509 v3
    EXPECT(ASN1_INTEGER_set_uint64(X509_get_serialNumber(certificate), recipe.serial) == 1);
    const auto from = static_cast<time_t>(recipe.dates.fromS);
    const auto until = static_cast<time_t>(recipe.dates.untilS);
    EXPECT(ASN1_TIME_set(X509_getm_notBefore(certificate), from) != nullptr);
    EXPECT(ASN1_TIME_set(X509_getm_notAfter(certificate), until) != nullptr);
    nameIt(certificate, recipe.name, issuer);
    EXPECT(X509_set_pubkey(certificate, key) == 1);
    const net::OpensslHandle<CONF, NCONF_free> settings(NCONF_new(nullptr));
    X509V3_CTX context{};
    X509V3_set_nconf(&context, settings.get());
    for (const auto& [nid, value] : recipe.extensions) {
        const net::OpensslHandle<X509_EXTENSION, X509_EXTENSION_free> extension(
            X509V3_EXT_nconf_nid(settings.get(), &context, nid, value.c_str()));
        EXPECT_TELLING(extension != nullptr, recipe.name << ": " << value);
        EXPECT(X509_add_ext(certificate, extension.get(), -1) == 1);
    }
    EXPECT(X509_sign(certificate, issuerKey, recipe.digest()) > 0);
    const int size = i2d_X509(certificate, nullptr);
    Bytes der(static_cast<size_t>(size > 0 ? size : 0));
    unsigned char* at = der.data();
    EXPECT(i2d_X509(certificate, &at) == size);
    return der;
}

inline Certificate read(const Bytes& der) {
    auto certificate = readCertificate(der);
    EXPECT(certificate.has_value());
    return certificate ? std::move(*certificate) : Certificate{};
}

inline std::string pemOf(const Bytes& der) {
    const satellite::net::BioHandle text(BIO_new(BIO_s_mem()));
    EXPECT(PEM_write_bio_X509(text.get(), read(der).x509.get()) == 1);
    const char* begin = nullptr;
    const long size = BIO_get_mem_data(text.get(), &begin);
    return {begin, static_cast<size_t>(size)};
}

// A key takes a while to make, so a suite makes one set.
struct Keys {
    net::KeyHandle root = makeKey();
    net::KeyHandle intermediate = makeKey();
    net::KeyHandle device = makeKey();
    net::KeyHandle link = makeKey();
    net::KeyHandle listRoot = makeKey();
    net::KeyHandle listSigner = makeKey();
    net::KeyHandle stranger = makeKey();
    net::KeyHandle small = makeKey(1024);
};

inline Recipe authority(std::string name, Validity dates, std::string constraints) {
    return {std::move(name),
            dates,
            {{NID_basic_constraints, std::move(constraints)},
             {NID_key_usage, "critical,keyCertSign,cRLSign"}}};
}

struct Issuer {
    Recipe recipe;
    EVP_PKEY* key = nullptr;
};

// A list of revoked certificates, right until a test changes a part.
struct ListRecipe {
    explicit ListRecipe(const Keys& keys)
        : signerKey(keys.listSigner.get()), rootKey(keys.listRoot.get()) {}

    EVP_PKEY* signerKey;            // in its certificate
    EVP_PKEY* signingKey = nullptr; // another that signs in its place
    EVP_PKEY* rootKey;
    Recipe root = authority("Test List Root", {NOW - 5 * YEAR, NOW + 15 * YEAR},
                            "critical,CA:TRUE,pathlen:1");
    Recipe signer{"Test List Signer", {NOW - 30 * DAY, NOW + 60 * DAY}, {}};
    DigestKind digest = EVP_sha256;
    Validity dates{NOW - DAY, NOW + DAY};
    std::vector<Bytes> keyHashes;
    std::vector<SerialRange> serials;

    Bytes bundle() const {
        ProtoWriter list;
        list.number(1, 0)
            .number(2, static_cast<uint64_t>(dates.fromS))
            .number(3, static_cast<uint64_t>(dates.untilS));
        for (const Bytes& hash : keyHashes) list.bytes(4, hash);
        for (const SerialRange& range : serials) {
            list.bytes(5, ProtoWriter{}
                              .bytes(1, range.issuerKeyHash)
                              .number(2, range.first)
                              .number(3, range.last)
                              .take());
        }
        const Bytes signedPart = list.take();
        const Bytes crl = ProtoWriter{}
                              .bytes(1, signedPart)
                              .bytes(2, issue(signer, signerKey, root.name, rootKey))
                              .bytes(3, signedWith(signingKey != nullptr ? signingKey : signerKey,
                                                   digest, signedPart))
                              .take();
        return ProtoWriter{}.bytes(1, crl).take();
    }
};

struct Proof {
    explicit Proof(const Keys& all)
        : keys(all), deviceKey(all.device.get()), rootKey(all.root.get()) {
        between.push_back({authority("Test Intermediate", {NOW - 2 * YEAR, NOW + 8 * YEAR},
                                     "critical,CA:TRUE,pathlen:0"),
                           all.intermediate.get()});
        for (size_t i = 0; i < nonce.size(); i++) nonce[i] = static_cast<uint8_t>(0xA0 + i);
        nonceSigned.assign(nonce.begin(), nonce.end());
        nonceSaid = nonceSigned;
    }

    const Keys& keys;
    EVP_PKEY* deviceKey;
    EVP_PKEY* rootKey;
    Recipe root = authority("Test Root", {NOW - 5 * YEAR, NOW + 15 * YEAR}, "critical,CA:TRUE");
    std::vector<Issuer> between; // from the one above the device up
    Recipe device{"Test Device",
                  {NOW - YEAR, NOW + 9 * YEAR},
                  {{NID_basic_constraints, "critical,CA:FALSE"},
                   {NID_key_usage, "critical,digitalSignature"},
                   {NID_ext_key_usage, "clientAuth"}}};
    Recipe link{"Test Link", {NOW - HOUR, NOW + 47 * HOUR}, {}};

    AuthNonce nonce{};                // the one the PC sent
    std::optional<Bytes> nonceSaid;   // the one the answer says it is over
    Bytes nonceSigned;                // the one the signature is over
    std::optional<Bytes> linkSigned;  // another certificate than the link's, signed instead
    DigestKind digest = EVP_sha256;   // the signature's
    std::optional<uint64_t> hash = 1; // what the answer says of that
    std::optional<uint64_t> scheme;
    std::vector<Bytes> sentBefore; // certificates that lead nowhere
    std::optional<ListRecipe> revocations;

    const Recipe& issuerOf(size_t at) const {
        return at < between.size() ? between[at].recipe : root;
    }
    EVP_PKEY* issuerKeyOf(size_t at) const {
        return at < between.size() ? between[at].key : rootKey;
    }

    Bytes rootDer() const { return issue(root, rootKey, root.name, rootKey); }
    Bytes linkDer() const { return issue(link, keys.link.get(), link.name, keys.link.get()); }
    Bytes deviceDer() const { return issue(device, deviceKey, issuerOf(0).name, issuerKeyOf(0)); }
    Bytes betweenDer(size_t at) const {
        return issue(between[at].recipe, between[at].key, issuerOf(at + 1).name,
                     issuerKeyOf(at + 1));
    }

    Bytes answer() const {
        const Bytes covered = nonceSigned + linkSigned.value_or(linkDer());
        ProtoWriter out;
        out.bytes(1, signedWith(deviceKey, digest, covered)).bytes(2, deviceDer());
        for (const Bytes& one : sentBefore) out.bytes(3, one);
        for (size_t i = 0; i < between.size(); i++) out.bytes(3, betweenDer(i));
        if (scheme) out.number(4, *scheme);
        if (nonceSaid) out.bytes(5, *nonceSaid);
        if (hash) out.number(6, *hash);
        if (revocations) out.bytes(7, revocations->bundle());
        return ProtoWriter{}.bytes(2, out.take()).take();
    }

    CastAnchors anchors() const {
        CastAnchors out;
        out.devices.push_back(read(rootDer()));
        const ListRecipe list(keys);
        out.revocations.push_back(
            read(issue(list.root, list.rootKey, list.root.name, list.rootKey)));
        return out;
    }

    AuthFault judgeBy(const CastAnchors& trusted) const {
        return judgeDevice({answer(), linkDer(), nonce, NOW}, trusted);
    }
    AuthFault judge() const { return judgeBy(anchors()); }
};

} // namespace satellite::cast::test
