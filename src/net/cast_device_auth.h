// SPDX-License-Identifier: LGPL-3.0-or-later

// Judges whether the device at the other end of a link proved that it is a Cast device
// that can show a picture (core/cast/device_auth.h has the messages). A function of what
// it is given: no socket, no clock and no setting. SECURITY.md says what the proof is
// worth.
#pragma once

#include "core/cast/device_auth.h"
#include "net/cast_certificates.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace satellite::cast {

struct CastAnchors {
    std::vector<Certificate> devices;     // the authorities above every device
    std::vector<Certificate> revocations; // the one above whoever signs a revocation list
    // Signed by Google and applied for good: the devices on it are never trusted again.
    std::optional<RevocationList> known;
};

// Google's. `extraRoot` is one more authority for devices, as PEM: the stand-in device a
// developer runs has a chain of its own (net/cast_development.h decides who may name one).
CastAnchors castAnchors(std::string_view extraRoot = {});

struct AuthEvidence {
    ByteView answer;          // the payload the device answered the challenge with
    ByteView linkCertificate; // the TLS certificate it showed on the same link, as DER
    AuthNonce nonce;          // the one this link was challenged with
    int64_t nowS = 0;
};

AuthFault judgeDevice(const AuthEvidence& evidence, const CastAnchors& anchors);

// Whether the list was signed by who may sign one, and is in force at `nowS`.
bool isInForce(const RevocationList& list, const std::vector<Certificate>& roots, int64_t nowS);

} // namespace satellite::cast
