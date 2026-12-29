// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/bits.h"
#include "net/openssl_handles.h"

#include <openssl/rand.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite::net {

enum class SelfSignedKeyKind : uint8_t { Rsa2048, EcP256 };

struct SelfSignedX509 {
    KeyHandle key;
    X509Handle cert;
};

inline std::optional<SelfSignedX509>
generateSelfSignedX509(SelfSignedKeyKind kind, std::string_view commonName, long validDays) {
    KeyHandle key(kind == SelfSignedKeyKind::EcP256 ? EVP_EC_gen("P-256") : EVP_RSA_gen(2048));
    if (!key) return std::nullopt;

    X509Handle cert(X509_new());
    if (!cert || X509_set_version(cert.get(), 2) != 1) return std::nullopt;

    std::array<uint8_t, 8> serialBytes{};
    if (RAND_bytes(serialBytes.data(), static_cast<int>(serialBytes.size())) != 1) {
        return std::nullopt;
    }
    uint64_t serial = bits::loadBe64(serialBytes.data()) & 0x7FFFFFFFFFFFFFFFULL;
    if (serial == 0U) serial = 1U;
    if (ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert.get()), serial) != 1) {
        return std::nullopt;
    }

    constexpr long CLOCK_SKEW_GRACE_S = -86'400L;
    if (X509_gmtime_adj(X509_getm_notBefore(cert.get()), CLOCK_SKEW_GRACE_S) == nullptr ||
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), validDays * 86'400L) == nullptr) {
        return std::nullopt;
    }

    X509NameHandle name(X509_NAME_new());
    const std::string cn(commonName);
    if (!name ||
        X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1,
                                   0) != 1 ||
        X509_set_subject_name(cert.get(), name.get()) != 1 ||
        X509_set_issuer_name(cert.get(), name.get()) != 1 ||
        X509_set_pubkey(cert.get(), key.get()) != 1 ||
        X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) {
        return std::nullopt;
    }
    return SelfSignedX509{std::move(key), std::move(cert)};
}

} // namespace satellite::net
