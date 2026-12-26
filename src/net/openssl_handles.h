// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <openssl/asn1.h>
#include <openssl/bio.h>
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
