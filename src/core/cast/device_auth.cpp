// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/device_auth.h"

#include <algorithm>
#include <limits>

namespace satellite::cast {

namespace {

// Chromium's cast_channel.proto.
namespace message { // DeviceAuthMessage
constexpr uint32_t CHALLENGE = 1;
constexpr uint32_t RESPONSE = 2;
constexpr uint32_t ERROR_REPLY = 3;
} // namespace message
namespace challenge { // AuthChallenge
constexpr uint32_t NONCE = 2;
constexpr uint32_t HASH = 3;
} // namespace challenge
namespace response { // AuthResponse
constexpr uint32_t SIGNATURE = 1;
constexpr uint32_t CERTIFICATE = 2;
constexpr uint32_t INTERMEDIATE = 3;
constexpr uint32_t SCHEME = 4;
constexpr uint32_t NONCE = 5;
constexpr uint32_t HASH = 6;
constexpr uint32_t REVOCATIONS = 7;
} // namespace response
constexpr uint64_t SCHEME_PKCS1_V15 = 1; // 0 is unspecified, 2 is PSS
constexpr uint64_t HASH_SHA1 = 0;
constexpr uint64_t HASH_SHA256 = 1;

// Chromium's revocation.proto.
namespace list { // Crl
constexpr uint32_t SIGNED_PART = 1;
constexpr uint32_t SIGNER_CERTIFICATE = 2;
constexpr uint32_t SIGNATURE = 3;
} // namespace list
namespace revoked { // TbsCrl
constexpr uint32_t VERSION = 1;
constexpr uint32_t NOT_BEFORE = 2;
constexpr uint32_t NOT_AFTER = 3;
constexpr uint32_t KEY_HASH = 4;
constexpr uint32_t SERIALS = 5;
} // namespace revoked
namespace serials { // SerialNumberRange
constexpr uint32_t ISSUER_KEY_HASH = 1;
constexpr uint32_t FIRST = 2;
constexpr uint32_t LAST = 3;
} // namespace serials
constexpr uint32_t BUNDLE_LIST = 1; // CrlBundle
constexpr uint64_t KNOWN_LIST_VERSION = 0;

constexpr int64_t DAY_S = 86'400;
constexpr int64_t YEAR_S = 365 * DAY_S;
constexpr int64_t LONGEST_LINK_S = 4 * DAY_S;
constexpr int64_t LONG_TERM_S = 5 * YEAR_S;
constexpr int64_t GRACE_S = 15 * YEAR_S;
constexpr int64_t GRACE_MARGIN_S = 7 * DAY_S;
// No certificate can say a year above 9999, so a date outside of these is no date.
constexpr int64_t LAST_DATE_S = 300'000'000'000;

AuthFault readResponse(ByteView bytes, AuthAnswer& out) {
    uint64_t scheme = SCHEME_PKCS1_V15;
    uint64_t hash = HASH_SHA1;
    ProtoReader in(bytes);
    bool good = true;
    while (const auto field = in.next()) {
        switch (field->number) {
        case response::SIGNATURE:
            good = field->read(out.signature);
            break;
        case response::CERTIFICATE:
            good = field->read(out.certificate);
            break;
        case response::INTERMEDIATE:
            good = field->read(out.intermediates.emplace_back()) &&
                   out.intermediates.size() <= MAX_INTERMEDIATES;
            break;
        case response::SCHEME:
            good = field->read(scheme);
            break;
        case response::NONCE:
            good = field->read(out.nonce);
            break;
        case response::HASH:
            good = field->read(hash);
            break;
        case response::REVOCATIONS:
            good = field->read(out.revocations);
            break;
        default:
            break;
        }
        if (!good) return AuthFault::Unreadable;
    }
    if (!in.good() || out.signature.empty() || out.certificate.empty()) {
        return AuthFault::Unreadable;
    }
    if (scheme > SCHEME_PKCS1_V15 || hash > HASH_SHA256) return AuthFault::Scheme;
    out.hash = hash == HASH_SHA1 ? SignatureHash::Sha1 : SignatureHash::Sha256;
    return AuthFault::None;
}

bool readSerials(ByteView bytes, SerialRange& out) {
    ProtoReader in(bytes);
    bool good = true;
    while (const auto field = in.next()) {
        switch (field->number) {
        case serials::ISSUER_KEY_HASH:
            good = field->read(out.issuerKeyHash);
            break;
        case serials::FIRST:
            good = field->read(out.first);
            break;
        case serials::LAST:
            good = field->read(out.last);
            break;
        default:
            break;
        }
        if (!good) return false;
    }
    return in.good() && out.first <= out.last;
}

bool readDate(const ProtoField& field, int64_t& out) {
    uint64_t seconds = 0;
    if (!field.read(seconds) || seconds > uint64_t{LAST_DATE_S}) return false;
    out = static_cast<int64_t>(seconds);
    return true;
}

bool readSignedPart(ByteView bytes, uint64_t& version, RevocationList& out) {
    ProtoReader in(bytes);
    bool good = true;
    while (const auto field = in.next()) {
        switch (field->number) {
        case revoked::VERSION:
            good = field->read(version);
            break;
        case revoked::NOT_BEFORE:
            good = readDate(*field, out.dates.fromS);
            break;
        case revoked::NOT_AFTER:
            good = readDate(*field, out.dates.untilS);
            break;
        case revoked::KEY_HASH:
            good = field->read(out.keyHashes.emplace_back());
            break;
        case revoked::SERIALS: {
            ByteView range;
            good = field->read(range) && readSerials(range, out.serials.emplace_back());
            break;
        }
        default:
            break;
        }
        if (!good) return false;
    }
    return in.good();
}

bool readList(ByteView bytes, uint64_t& version, RevocationList& out) {
    ProtoReader in(bytes);
    bool good = true;
    while (const auto field = in.next()) {
        switch (field->number) {
        case list::SIGNED_PART:
            good = field->read(out.signedPart);
            break;
        case list::SIGNER_CERTIFICATE:
            good = field->read(out.signerCertificate);
            break;
        case list::SIGNATURE:
            good = field->read(out.signature);
            break;
        default:
            break;
        }
        if (!good) return false;
    }
    return in.good() && !out.signedPart.empty() && !out.signerCertificate.empty() &&
           !out.signature.empty() && readSignedPart(out.signedPart, version, out);
}

bool same(ByteView a, ByteView b) noexcept {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
}

} // namespace

const char* authFaultText(AuthFault fault) noexcept {
    switch (fault) {
    case AuthFault::None:
        return "nothing is wrong with it";
    case AuthFault::Unreadable:
        return "its answer cannot be read";
    case AuthFault::DeviceError:
        return "it answered that it cannot";
    case AuthFault::LinkDates:
        return "the certificate of its connection is not valid now";
    case AuthFault::LinkLifetime:
        return "the certificate of its connection is valid for too long";
    case AuthFault::Nonce:
        return "it answered another challenge";
    case AuthFault::Scheme:
        return "it signed in a way no Cast device does";
    case AuthFault::UnknownRoot:
        return "its certificates do not end at an authority for Cast devices";
    case AuthFault::BadChain:
        return "a certificate above its own does not hold";
    case AuthFault::OutOfDate:
        return "one of its certificates is not valid now";
    case AuthFault::NoDevice:
        return "its own certificate is not one for a device";
    case AuthFault::Revoked:
        return "its certificate was revoked";
    case AuthFault::SoundOnly:
        return "it is certified for sound alone";
    case AuthFault::Signature:
        return "its signature is not over this connection";
    }
    return "";
}

Bytes encodeAuthChallenge(const AuthNonce& nonce) {
    const Bytes inner =
        ProtoWriter{}.bytes(challenge::NONCE, nonce).number(challenge::HASH, HASH_SHA256).take();
    return ProtoWriter{}.bytes(message::CHALLENGE, inner).take();
}

AuthFault readAuthAnswer(ByteView payload, AuthAnswer& out) {
    std::optional<ByteView> answer;
    bool error = false;
    ProtoReader in(payload);
    while (const auto field = in.next()) {
        if (field->number == message::ERROR_REPLY) error = true;
        if (field->number == message::RESPONSE) {
            ByteView bytes;
            if (!field->read(bytes)) return AuthFault::Unreadable;
            answer = bytes;
        }
    }
    if (!in.good()) return AuthFault::Unreadable;
    if (error) return AuthFault::DeviceError;
    return answer ? readResponse(*answer, out) : AuthFault::Unreadable;
}

AuthFault judgeLinkDates(const Validity& link, int64_t nowS) noexcept {
    if (!holdsAt(link, nowS)) return AuthFault::LinkDates;
    return link.untilS > nowS + LONGEST_LINK_S ? AuthFault::LinkLifetime : AuthFault::None;
}

std::optional<int64_t> graceTime(std::span<const Validity> chain, int64_t nowS) noexcept {
    if (chain.empty()) return std::nullopt;
    int64_t firstEndS = std::numeric_limits<int64_t>::max();
    for (const Validity& dates : chain) {
        const bool readable = dates.fromS >= -LAST_DATE_S && dates.untilS <= LAST_DATE_S;
        if (!readable || dates.fromS + LONG_TERM_S >= dates.untilS) return std::nullopt;
        firstEndS = std::min(firstEndS, dates.untilS);
    }
    const bool ranOut = firstEndS <= nowS;
    if (!ranOut || nowS > chain.front().untilS + GRACE_S) return std::nullopt;
    return firstEndS - GRACE_MARGIN_S;
}

bool RevocationList::namesKey(ByteView keyHash) const noexcept {
    return std::any_of(keyHashes.begin(), keyHashes.end(),
                       [&](const Bytes& one) { return same(one, keyHash); });
}

bool RevocationList::namesSerial(ByteView issuerKeyHash, uint64_t serial) const noexcept {
    return std::any_of(serials.begin(), serials.end(), [&](const SerialRange& range) {
        return same(range.issuerKeyHash, issuerKeyHash) && range.first <= serial &&
               serial <= range.last;
    });
}

std::optional<RevocationList> readRevocationList(ByteView bundle) {
    ProtoReader in(bundle);
    while (const auto field = in.next()) {
        ByteView bytes;
        if (field->number != BUNDLE_LIST || !field->read(bytes)) continue;
        uint64_t version = KNOWN_LIST_VERSION;
        RevocationList out;
        const bool whole = readList(bytes, version, out);
        if (version != KNOWN_LIST_VERSION) continue;
        if (!whole) return std::nullopt;
        return out;
    }
    return std::nullopt;
}

} // namespace satellite::cast
