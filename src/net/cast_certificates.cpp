// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_certificates.h"

#include "core/bits.h"

#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <ctime>
#include <span>
#include <utility>

namespace satellite::cast {

using net::BasicConstraintsHandle;
using net::BioHandle;
using net::KeyContextHandle;
using net::NameConstraintsHandle;
using net::ObjectHandle;
using net::PoliciesHandle;
using net::X509Handle;

namespace {

constexpr int LEAST_KEY_BITS = 2048;
constexpr uint64_t LONGEST_PATH_LIMIT = 0xFF; // more is no limit but a mistake
constexpr size_t MOST_BETWEEN = 3;            // the most any genuine device has is two
constexpr int MOST_SIGNATURE_CHECKS = 64;     // a device picks what is tried
constexpr const char* SOUND_ONLY_POLICY = "1.3.6.1.4.1.11129.2.5.2";

// ---- RSASSA-PKCS1-v1_5 --------------------------------------------------------------

// A digest, and what stands in front of it in a signature (RFC 8017, 9.2, note 1).
struct Digest {
    int certificateNid; // the algorithm's name in a certificate
    const EVP_MD* (*algorithm)();
    std::span<const uint8_t> prefix;
};

constexpr std::array<uint8_t, 15> SHA1_PREFIX = {0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2B, 0x0E,
                                                 0x03, 0x02, 0x1A, 0x05, 0x00, 0x04, 0x14};
constexpr std::array<uint8_t, 19> SHA256_PREFIX = {0x30, 0x31, 0x30, 0x0D, 0x06, 0x09, 0x60,
                                                   0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02,
                                                   0x01, 0x05, 0x00, 0x04, 0x20};
constexpr std::array<uint8_t, 19> SHA384_PREFIX = {0x30, 0x41, 0x30, 0x0D, 0x06, 0x09, 0x60,
                                                   0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02,
                                                   0x02, 0x05, 0x00, 0x04, 0x30};
constexpr std::array<uint8_t, 19> SHA512_PREFIX = {0x30, 0x51, 0x30, 0x0D, 0x06, 0x09, 0x60,
                                                   0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02,
                                                   0x03, 0x05, 0x00, 0x04, 0x40};

constexpr std::array<Digest, 4> DIGESTS = {{
    {NID_sha1WithRSAEncryption, EVP_sha1, SHA1_PREFIX},
    {NID_sha256WithRSAEncryption, EVP_sha256, SHA256_PREFIX},
    {NID_sha384WithRSAEncryption, EVP_sha384, SHA384_PREFIX},
    {NID_sha512WithRSAEncryption, EVP_sha512, SHA512_PREFIX},
}};

const Digest& digestOf(SignatureHash hash) noexcept {
    return hash == SignatureHash::Sha1 ? DIGESTS[0] : DIGESTS[1];
}

Bytes encodedDigest(const Digest& digest, ByteView data) {
    std::array<uint8_t, EVP_MAX_MD_SIZE> hash{};
    unsigned int size = 0;
    if (EVP_Digest(data.data(), data.size(), hash.data(), &size, digest.algorithm(), nullptr) !=
        1) {
        return {};
    }
    Bytes out(digest.prefix.begin(), digest.prefix.end());
    out.insert(out.end(), hash.begin(), hash.begin() + size);
    return out;
}

// What the key's owner put under the signature, without its padding; nothing when the
// padding is wrong.
Bytes signedContent(EVP_PKEY* key, ByteView signature) {
    const KeyContextHandle context(EVP_PKEY_CTX_new(key, nullptr));
    if (!context || EVP_PKEY_verify_recover_init(context.get()) != 1 ||
        EVP_PKEY_CTX_set_rsa_padding(context.get(), RSA_PKCS1_PADDING) != 1) {
        return {};
    }
    Bytes out(static_cast<size_t>(EVP_PKEY_get_size(key)));
    size_t size = out.size();
    if (EVP_PKEY_verify_recover(context.get(), out.data(), &size, signature.data(),
                                signature.size()) != 1) {
        return {};
    }
    out.resize(size);
    return out;
}

// The content is compared whole with the one that would be right, never taken apart. No
// digest is named to OpenSSL, whose configuration may forbid SHA-1 for a signature.
bool holds(const X509* signer, const Digest& digest, ByteView data, ByteView signature) {
    EVP_PKEY* key = X509_get0_pubkey(signer);
    if (key == nullptr || EVP_PKEY_get_base_id(key) != EVP_PKEY_RSA) return false;
    if (signature.size() != static_cast<size_t>(EVP_PKEY_get_size(key))) return false;
    const Bytes expected = encodedDigest(digest, data);
    return !expected.empty() && signedContent(key, signature) == expected;
}

// ---- One certificate ----------------------------------------------------------------

std::optional<int64_t> secondsOf(const ASN1_TIME* time) {
    std::tm parts{};
    if (time == nullptr || ASN1_TIME_to_tm(time, &parts) != 1) return std::nullopt;
    const std::chrono::year_month_day day{
        std::chrono::year{parts.tm_year + 1900},
        std::chrono::month{static_cast<unsigned>(parts.tm_mon + 1)},
        std::chrono::day{static_cast<unsigned>(parts.tm_mday)}};
    if (!day.ok()) return std::nullopt;
    const std::chrono::sys_seconds at =
        std::chrono::sys_days{day} + std::chrono::hours{parts.tm_hour} +
        std::chrono::minutes{parts.tm_min} + std::chrono::seconds{parts.tm_sec};
    return at.time_since_epoch().count();
}

// The element at the front of `der`, with its tag and length.
std::optional<size_t> elementSize(ByteView der, size_t& headerSize) {
    const unsigned char* at = der.data();
    long length = 0;
    int tag = 0;
    int tagClass = 0;
    if (der.size() > LONG_MAX) return std::nullopt;
    const int form = ASN1_get_object(&at, &length, &tag, &tagClass, static_cast<long>(der.size()));
    constexpr uint32_t UNREADABLE = 0x80;
    if (bits::anySet(static_cast<uint32_t>(form), UNREADABLE) || tag != V_ASN1_SEQUENCE) {
        return std::nullopt;
    }
    headerSize = static_cast<size_t>(at - der.data());
    return headerSize + static_cast<size_t>(length);
}

// A certificate is a sequence whose first element is what its issuer signed.
std::optional<ByteView> signedPartOf(ByteView der) {
    size_t header = 0;
    const auto whole = elementSize(der, header);
    if (!whole || *whole != der.size()) return std::nullopt;
    const ByteView inside = der.subspan(header);
    size_t innerHeader = 0;
    const auto size = elementSize(inside, innerHeader);
    if (!size || *size > inside.size()) return std::nullopt;
    return inside.first(*size);
}

bool isUnderstood(int nid) noexcept {
    return nid == NID_basic_constraints || nid == NID_key_usage || nid == NID_ext_key_usage ||
           nid == NID_name_constraints || nid == NID_certificate_policies;
}

bool everyCriticalExtensionIsUnderstood(const X509* certificate) {
    const int count = X509_get_ext_count(certificate);
    for (int i = 0; i < count; i++) {
        auto* extension = X509_get_ext(certificate, i);
        if (X509_EXTENSION_get_critical(extension) != 0 &&
            !isUnderstood(OBJ_obj2nid(X509_EXTENSION_get_object(extension)))) {
            return false;
        }
    }
    return true;
}

void freeMappings(POLICY_MAPPINGS* all) { sk_POLICY_MAPPING_pop_free(all, POLICY_MAPPING_free); }

// Policies are not otherwise acted on, but RFC 5280, 6.1.4 (a) allows none of these.
bool mapsAnyPolicy(const X509* certificate) {
    const net::OpensslHandle<POLICY_MAPPINGS, freeMappings> mappings(static_cast<POLICY_MAPPINGS*>(
        X509_get_ext_d2i(certificate, NID_policy_mappings, nullptr, nullptr)));
    if (!mappings) return X509_get_ext_by_NID(certificate, NID_policy_mappings, -1) >= 0;
    const int count = sk_POLICY_MAPPING_num(mappings.get());
    for (int i = 0; i < count; i++) {
        const POLICY_MAPPING* one = sk_POLICY_MAPPING_value(mappings.get(), i);
        if (OBJ_obj2nid(one->issuerDomainPolicy) == NID_any_policy ||
            OBJ_obj2nid(one->subjectDomainPolicy) == NID_any_policy) {
            return true;
        }
    }
    return false;
}

// What is asked of every certificate in a chain, the root included.
bool isSound(X509* certificate) {
    const X509_ALGOR* outer = nullptr;
    X509_get0_signature(nullptr, &outer, certificate);
    if (X509_ALGOR_cmp(X509_get0_tbs_sigalg(certificate), outer) != 0) return false;
    const EVP_PKEY* key = X509_get0_pubkey(certificate);
    return key != nullptr && EVP_PKEY_get_base_id(key) == EVP_PKEY_RSA &&
           EVP_PKEY_get_bits(key) >= LEAST_KEY_BITS &&
           !bits::anySet(X509_get_extension_flags(certificate), EXFLAG_INVALID) &&
           everyCriticalExtensionIsUnderstood(certificate) && !mapsAnyPolicy(certificate);
}

// X509_get_key_usage and its like answer with every bit set for one that has none.
bool hasKeyUsage(X509* certificate) { return X509_get_key_usage(certificate) != UINT32_MAX; }

bool mayBeAClient(X509* certificate) {
    constexpr uint32_t CLIENT_OR_ANY = uint32_t{XKU_SSL_CLIENT} | uint32_t{XKU_ANYEKU};
    return bits::anySet(X509_get_extended_key_usage(certificate), CLIENT_OR_ANY);
}

bool hasCommonName(const X509* certificate) {
    const auto* name = X509_get_subject_name(certificate);
    const int at = X509_NAME_get_index_by_NID(name, NID_commonName, -1);
    if (at < 0) return false;
    const auto* value = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, at));
    return ASN1_STRING_length(value) > 0;
}

bool isADevice(X509* certificate) {
    return isSound(certificate) && hasKeyUsage(certificate) &&
           bits::anySet(X509_get_key_usage(certificate), KU_DIGITAL_SIGNATURE) &&
           mayBeAClient(certificate) && hasCommonName(certificate);
}

// Whether it may certify others, `below` of them between it and the one at the end.
bool mayCertify(X509* certificate, size_t below) {
    if (!isSound(certificate) || !mayBeAClient(certificate)) return false;
    // Set for one that says nothing about it, which is allowed.
    if (!bits::anySet(X509_get_key_usage(certificate), KU_KEY_CERT_SIGN)) return false;
    const BasicConstraintsHandle constraints(static_cast<BASIC_CONSTRAINTS*>(
        X509_get_ext_d2i(certificate, NID_basic_constraints, nullptr, nullptr)));
    if (!constraints || constraints->ca == 0) return false;
    if (constraints->pathlen == nullptr) return true;
    uint64_t limit = 0;
    return ASN1_INTEGER_get_uint64(&limit, constraints->pathlen) == 1 &&
           limit <= LONGEST_PATH_LIMIT && below <= limit;
}

bool isSelfIssued(const Certificate& one) {
    return X509_NAME_cmp(X509_get_subject_name(one.x509.get()),
                         X509_get_issuer_name(one.x509.get())) == 0;
}

// ---- The chain ----------------------------------------------------------------------

using Links = std::vector<const Certificate*>; // from the end up

// How many certificates between `links[at]` and the end count against its limit.
size_t countBelow(const Links& links, size_t at) {
    return static_cast<size_t>(
        std::count_if(links.begin() + 1, links.begin() + static_cast<std::ptrdiff_t>(at),
                      [](const Certificate* one) { return !isSelfIssued(*one); }));
}

// Whether the names below `links[at]` are ones it may certify.
bool namesAreAllowed(const Links& links, size_t at) {
    const X509* issuer = links[at]->x509.get();
    const NameConstraintsHandle constraints(static_cast<NAME_CONSTRAINTS*>(
        X509_get_ext_d2i(issuer, NID_name_constraints, nullptr, nullptr)));
    if (!constraints) return X509_get_ext_by_NID(issuer, NID_name_constraints, -1) < 0;
    for (size_t i = 0; i < at; i++) {
        const bool exempt = i != 0 && isSelfIssued(*links[i]);
        if (!exempt &&
            NAME_CONSTRAINTS_check(links[i]->x509.get(), constraints.get()) != X509_V_OK) {
            return false;
        }
    }
    return true;
}

// Every date but the root's: that one is trusted for being here, not for its dates.
bool datesHold(const Links& links, CertificateUse use, int64_t nowS) {
    std::vector<Validity> dates;
    for (size_t i = 0; i + 1 < links.size(); i++) dates.push_back(links[i]->dates);
    const auto allHoldAt = [&](int64_t atS) {
        return std::all_of(dates.begin(), dates.end(),
                           [&](const Validity& one) { return holdsAt(one, atS); });
    };
    if (allHoldAt(nowS)) return true;
    if (use != CertificateUse::Device) return false;
    const auto grace = graceTime(dates, nowS);
    return grace.has_value() && allHoldAt(*grace);
}

AuthFault judgeLinks(const Links& links, CertificateUse use, int64_t nowS) {
    X509* end = links.front()->x509.get();
    if (use == CertificateUse::Device ? !isADevice(end) : !isSound(end)) {
        return AuthFault::NoDevice;
    }
    for (size_t i = 1; i < links.size(); i++) {
        if (!mayCertify(links[i]->x509.get(), countBelow(links, i)) || !namesAreAllowed(links, i)) {
            return AuthFault::BadChain;
        }
    }
    return datesHold(links, use, nowS) ? AuthFault::None : AuthFault::OutOfDate;
}

class ChainSearch {
  public:
    ChainSearch(CertificateUse use, const std::vector<Certificate>& between,
                const std::vector<Certificate>& roots, int64_t nowS)
        : use_(use), between_(between), roots_(roots), nowS_(nowS) {}

    CertificateChain from(const Certificate& end) {
        links_ = {&end};
        if (climb()) return {AuthFault::None, std::move(links_)};
        return {fault_, {}};
    }

  private:
    // Tries every way up from the last of `links_`, and leaves the first good one there.
    bool climb() {
        const Certificate& top = *links_.back();
        for (const Certificate& root : roots_) {
            if (certified(root, top) && holdsWith(root)) return true;
        }
        if (links_.size() > MOST_BETWEEN) return false;
        for (const Certificate& next : between_) {
            const bool used = std::find(links_.begin(), links_.end(), &next) != links_.end();
            if (used || !certified(next, top)) continue;
            links_.push_back(&next);
            if (climb()) return true;
            links_.pop_back();
        }
        return false;
    }

    bool holdsWith(const Certificate& root) {
        links_.push_back(&root);
        const AuthFault fault = judgeLinks(links_, use_, nowS_);
        if (fault == AuthFault::None) return true;
        if (fault_ == AuthFault::UnknownRoot) fault_ = fault;
        links_.pop_back();
        return false;
    }

    bool certified(const Certificate& issuer, const Certificate& subject) {
        if (X509_NAME_cmp(X509_get_subject_name(issuer.x509.get()),
                          X509_get_issuer_name(subject.x509.get())) != 0) {
            return false;
        }
        if (checksLeft_ == 0) return false;
        checksLeft_--;
        const ASN1_BIT_STRING* signature = nullptr;
        X509_get0_signature(&signature, nullptr, subject.x509.get());
        const int algorithm = X509_get_signature_nid(subject.x509.get());
        const auto* const digest =
            std::find_if(DIGESTS.begin(), DIGESTS.end(),
                         [&](const Digest& one) { return one.certificateNid == algorithm; });
        return digest != DIGESTS.end() &&
               holds(issuer.x509.get(), *digest, subject.signedPart,
                     {ASN1_STRING_get0_data(signature),
                      static_cast<size_t>(ASN1_STRING_length(signature))});
    }

    const CertificateUse use_;
    const std::vector<Certificate>& between_;
    const std::vector<Certificate>& roots_;
    const int64_t nowS_;
    Links links_;
    AuthFault fault_ = AuthFault::UnknownRoot;
    int checksLeft_ = MOST_SIGNATURE_CHECKS;
};

} // namespace

std::optional<Certificate> readCertificate(ByteView der) {
    Certificate out;
    out.der.assign(der.begin(), der.end());
    const auto signedPart = signedPartOf(out.der);
    if (!signedPart) return std::nullopt;
    out.signedPart = *signedPart;

    const unsigned char* at = out.der.data();
    out.x509.reset(d2i_X509(nullptr, &at, static_cast<long>(out.der.size())));
    if (!out.x509 || at != out.der.data() + out.der.size()) return std::nullopt;

    const auto from = secondsOf(X509_get0_notBefore(out.x509.get()));
    const auto until = secondsOf(X509_get0_notAfter(out.x509.get()));
    if (!from || !until) return std::nullopt;
    out.dates = {*from, *until};
    return out;
}

std::optional<Bytes> certificateFromPem(std::string_view pem) {
    if (pem.size() > INT_MAX) return std::nullopt;
    const BioHandle text(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    if (!text) return std::nullopt;
    const X509Handle certificate(PEM_read_bio_X509(text.get(), nullptr, nullptr, nullptr));
    if (!certificate) return std::nullopt;
    const int size = i2d_X509(certificate.get(), nullptr);
    if (size <= 0) return std::nullopt;
    Bytes der(static_cast<size_t>(size));
    unsigned char* at = der.data();
    if (i2d_X509(certificate.get(), &at) != size) return std::nullopt;
    return der;
}

bool signedBy(const Certificate& signer, SignatureHash hash, ByteView data, ByteView signature) {
    return holds(signer.x509.get(), digestOf(hash), data, signature);
}

CertificateChain findChain(const Certificate& end, CertificateUse use,
                           const std::vector<Certificate>& between,
                           const std::vector<Certificate>& roots, int64_t nowS) {
    return ChainSearch(use, between, roots, nowS).from(end);
}

std::optional<bool> isForSoundOnly(const Certificate& certificate) {
    const X509* x509 = certificate.x509.get();
    const PoliciesHandle policies(static_cast<CERTIFICATEPOLICIES*>(
        X509_get_ext_d2i(x509, NID_certificate_policies, nullptr, nullptr)));
    if (!policies) {
        if (X509_get_ext_by_NID(x509, NID_certificate_policies, -1) >= 0) return std::nullopt;
        return false;
    }
    const ObjectHandle soundOnly(OBJ_txt2obj(SOUND_ONLY_POLICY, 1));
    const int count = sk_POLICYINFO_num(policies.get());
    for (int i = 0; i < count; i++) {
        if (OBJ_cmp(sk_POLICYINFO_value(policies.get(), i)->policyid, soundOnly.get()) == 0) {
            return true;
        }
    }
    return false;
}

Bytes keyHashOf(const Certificate& certificate) {
    unsigned char* encoded = nullptr;
    const int size = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(certificate.x509.get()), &encoded);
    if (size <= 0) return {};
    Bytes hash(SHA256_DIGEST_LENGTH);
    const bool hashed = EVP_Digest(encoded, static_cast<size_t>(size), hash.data(), nullptr,
                                   EVP_sha256(), nullptr) == 1;
    OPENSSL_free(encoded);
    return hashed ? hash : Bytes{};
}

std::optional<uint64_t> serialOf(const Certificate& certificate) {
    uint64_t serial = 0;
    if (ASN1_INTEGER_get_uint64(&serial, X509_get0_serialNumber(certificate.x509.get())) != 1) {
        return std::nullopt;
    }
    return serial;
}

} // namespace satellite::cast
