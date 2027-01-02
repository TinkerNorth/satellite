// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/secret.h"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace satellite::net {

// An OpenSSL object, freed by the function that frees its kind.
template <auto FREE> struct OpensslFree {
    template <typename T> void operator()(T* object) const noexcept { FREE(object); }
};
template <typename T, auto FREE> using OpensslHandle = std::unique_ptr<T, OpensslFree<FREE>>;

// RAII BIO_s_mem() handle for secret PEM exports: unconditionally wipes the
// entire allocated BUF_MEM buffer (`bm->max` bytes) before BIO_free() on every
// exit path (success, partial write failure, or exception unwind).
struct WipingBioDeleter {
    void operator()(BIO* bio) const noexcept {
        if (bio == nullptr) return;
        BUF_MEM* bm = nullptr;
        if (BIO_get_mem_ptr(bio, &bm) == 1 && bm != nullptr && bm->data != nullptr &&
            bm->max > 0U) {
            secureWipe(bm->data, bm->max);
        }
        BIO_free(bio);
    }
};
using WipingBioHandle = std::unique_ptr<BIO, WipingBioDeleter>;

// Pre-grows a BIO_s_mem() buffer upfront so PEM_write_bio_PrivateKey() writes
// into a single buffer without OPENSSL_realloc() freeing unwiped prefixes.
inline constexpr size_t SECRET_KEY_BIO_INITIAL_BYTES = 8192U;

inline WipingBioHandle makePresizedSecretBio(size_t initialBytes = SECRET_KEY_BIO_INITIAL_BYTES) {
    WipingBioHandle bio(BIO_new(BIO_s_mem()));
    if (!bio) return {};
    BUF_MEM* bm = nullptr;
    if (BIO_get_mem_ptr(bio.get(), &bm) != 1 || bm == nullptr ||
        BUF_MEM_grow(bm, initialBytes) == 0U) {
        return {};
    }
    bm->length = 0U;
    return bio;
}

using X509Handle = OpensslHandle<X509, X509_free>;
using X509NameHandle = OpensslHandle<X509_NAME, X509_NAME_free>;
using KeyHandle = OpensslHandle<EVP_PKEY, EVP_PKEY_free>;
using KeyContextHandle = OpensslHandle<EVP_PKEY_CTX, EVP_PKEY_CTX_free>;
using BioHandle = OpensslHandle<BIO, BIO_free_all>;
using ObjectHandle = OpensslHandle<ASN1_OBJECT, ASN1_OBJECT_free>;
using BasicConstraintsHandle = OpensslHandle<BASIC_CONSTRAINTS, BASIC_CONSTRAINTS_free>;
using NameConstraintsHandle = OpensslHandle<NAME_CONSTRAINTS, NAME_CONSTRAINTS_free>;
using PoliciesHandle = OpensslHandle<CERTIFICATEPOLICIES, CERTIFICATEPOLICIES_free>;
using SslContextHandle = OpensslHandle<SSL_CTX, SSL_CTX_free>;
using SslHandle = OpensslHandle<SSL, SSL_free>;

// What an ASN.1 string holds. The call for its length has another name since OpenSSL 4.1,
// which warns of the old one.
inline std::span<const uint8_t> contentOf(const ASN1_STRING* string) noexcept {
#if OPENSSL_VERSION_PREREQ(4, 1)
    const size_t size = ASN1_STRING_get_length(string);
#else
    const auto size = static_cast<size_t>(ASN1_STRING_length(string));
#endif
    return {ASN1_STRING_get0_data(string), size};
}

} // namespace satellite::net
