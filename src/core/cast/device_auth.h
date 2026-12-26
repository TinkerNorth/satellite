// SPDX-License-Identifier: LGPL-3.0-or-later

// How a Cast device proves that it is one. The first message on a link challenges it with
// a fresh random nonce. It signs that nonce and the TLS certificate of the same link with
// the key its maker had certified, and answers with the signature, its certificates and,
// where it has one, a signed list of those that were revoked.
//
// Here is what needs no cryptography: the messages, the rules on dates, and the words for
// each way to fail. net/cast_device_auth.h judges an answer.
#pragma once

#include "core/cast/proto_wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace satellite::cast {

inline constexpr size_t AUTH_NONCE_SIZE = 16;
using AuthNonce = std::array<uint8_t, AUTH_NONCE_SIZE>;

// Why a device did not prove that it is a Cast device that can show a picture.
enum class AuthFault : uint8_t {
    None,         // it did
    Unreadable,   // what it sent is no answer
    DeviceError,  // it answered that it cannot
    LinkDates,    // the TLS certificate it signed is not valid now
    LinkLifetime, // or is valid for longer than any device makes one for
    Nonce,        // the answer is to another challenge
    Scheme,       // signed in a way no Cast device signs
    UnknownRoot,  // its certificates do not end at an authority for Cast devices
    BadChain,     // a certificate among them does not hold
    OutOfDate,    // or is not valid now
    NoDevice,     // its own certificate is not one for a device
    Revoked,
    SoundOnly, // certified to play sound and nothing else
    Signature, // its signature is not over this nonce and this link
};
// For the log: "The Cast device did not prove that it is one: <this>".
const char* authFaultText(AuthFault fault) noexcept;

enum class SignatureHash : uint8_t { Sha1, Sha256 };

struct AuthAnswer {
    Bytes signature;
    Bytes nonce; // the one it says it signed; empty when it says none
    Bytes certificate;
    std::vector<Bytes> intermediates; // in any order
    Bytes revocations;                // empty when it sent none
    SignatureHash hash = SignatureHash::Sha1;
};

// More certificates than any device has between its own and an authority's.
inline constexpr size_t MAX_INTERMEDIATES = 16;

Bytes encodeAuthChallenge(const AuthNonce& nonce);
// Reads the answer to one. `Unreadable`, `DeviceError` or `Scheme` when there is nothing
// to judge.
AuthFault readAuthAnswer(ByteView payload, AuthAnswer& out);

// ---- Dates, in seconds since 1970 --------------------------------------------------

struct Validity {
    int64_t fromS = 0;
    int64_t untilS = 0;
    bool operator==(const Validity&) const = default;
};
constexpr bool holdsAt(const Validity& dates, int64_t atS) noexcept {
    return dates.fromS <= atS && atS <= dates.untilS;
}

// Nobody vouches for the certificate of the link, which a device makes for itself every
// day or two. The device signs it, so its dates are the signature's.
AuthFault judgeLinkDates(const Validity& link, int64_t nowS) noexcept;

// Devices were sold with certificates for ten or twenty years that nothing can renew, and
// the authority above some has run out: Google goes on taking those. For a chain that is
// out of date, the time to judge it at instead; nothing when it is simply too old.
// `chain` is the device's own certificate and those above it, without the root's.
std::optional<int64_t> graceTime(std::span<const Validity> chain, int64_t nowS) noexcept;

// ---- Revocation ---------------------------------------------------------------------

struct SerialRange {
    Bytes issuerKeyHash; // SHA-256 of the issuer's public key, as its certificate has it
    uint64_t first = 0;
    uint64_t last = 0;
};

struct RevocationList {
    Bytes signedPart; // what the signature is over
    Bytes signerCertificate;
    Bytes signature; // RSASSA-PKCS1-v1_5 with SHA-256
    Validity dates;
    std::vector<Bytes> keyHashes;
    std::vector<SerialRange> serials;

    bool namesKey(ByteView keyHash) const noexcept;
    bool namesSerial(ByteView issuerKeyHash, uint64_t serial) const noexcept;
};

// The first list of a version this PC knows. Nothing when there is none or it is damaged.
std::optional<RevocationList> readRevocationList(ByteView bundle);

} // namespace satellite::cast
