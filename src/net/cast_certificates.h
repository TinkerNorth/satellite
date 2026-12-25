// SPDX-License-Identifier: LGPL-3.0-or-later

// The certificates a Cast device sends, read on OpenSSL and led up to an authority this
// PC trusts by the rules Chromium has for them (SECURITY.md lists them). OpenSSL's own
// path validation is not used: it goes by the machine's configuration, and a
// distribution that forbids SHA-1 there would refuse the certificates of most devices
// ever sold.
#pragma once

#include "core/cast/device_auth.h"
#include "net/openssl_handles.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::cast {

struct Certificate {
    net::X509Handle x509;
    Bytes der;
    ByteView signedPart; // of `der`: what its issuer signed
    Validity dates;
};

// Nothing for bytes that are no certificate, or that go on behind one.
std::optional<Certificate> readCertificate(ByteView der);
// The first certificate of a PEM text, as DER.
std::optional<Bytes> certificateFromPem(std::string_view pem);

// Whether `signature` is RSASSA-PKCS1-v1_5 over `data` by the key in `signer`.
bool signedBy(const Certificate& signer, SignatureHash hash, ByteView data, ByteView signature);

enum class CertificateUse : uint8_t {
    Device,     // signs for a device, on a link
    ListSigner, // signs a revocation list
};

struct CertificateChain {
    AuthFault fault = AuthFault::UnknownRoot;
    std::vector<const Certificate*> links; // from the one asked about to the root
};

// Any way up from `end` through `between` to one of `roots` that holds in full at
// `nowS`. Else the fault of the first way that came as far as a root.
CertificateChain findChain(const Certificate& end, CertificateUse use,
                           const std::vector<Certificate>& between,
                           const std::vector<Certificate>& roots, int64_t nowS);

// Whether the certificate is under the policy for devices that only play sound.
// Nothing when its policies cannot be read.
std::optional<bool> isForSoundOnly(const Certificate& certificate);

// What a revocation list names: SHA-256 of the SubjectPublicKeyInfo, and the serial
// number, which it can only name when that has 64 bits or fewer.
Bytes keyHashOf(const Certificate& certificate);
std::optional<uint64_t> serialOf(const Certificate& certificate);

} // namespace satellite::cast
