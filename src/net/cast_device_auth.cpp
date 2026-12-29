// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_device_auth.h"

#include "net/base64_util.h"
#include "net/cast_roots.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

namespace satellite::cast {

namespace {

using Links = std::vector<const Certificate*>; // from the device's own to the root

std::optional<std::vector<Certificate>> readAll(const std::vector<Bytes>& ders) {
    std::vector<Certificate> out;
    for (const Bytes& der : ders) {
        auto one = readCertificate(der);
        if (!one) return std::nullopt;
        out.push_back(std::move(*one));
    }
    return out;
}

void addAuthority(std::vector<Certificate>& out, std::string_view pem) {
    const auto der = certificateFromPem(pem);
    if (!der) return;
    auto one = readCertificate(*der);
    if (one) out.push_back(std::move(*one));
}

// A list names a certificate by its key, or by its serial number and the key above it.
bool names(const RevocationList& list, const Links& links) {
    for (size_t i = 0; i < links.size(); i++) {
        if (list.namesKey(keyHashOf(*links[i]))) return true;
        const auto serial = serialOf(*links[i]);
        if (i + 1 < links.size() && serial && list.namesSerial(keyHashOf(*links[i + 1]), *serial)) {
            return true;
        }
    }
    return false;
}

bool isRevoked(const Links& links, const Bytes& sent, const CastAnchors& anchors, int64_t nowS) {
    if (anchors.known && names(*anchors.known, links)) return true;
    const auto list = readRevocationList(sent);
    return list && names(*list, links) && isInForce(*list, anchors.revocations, nowS);
}

AuthFault judgePolicies(const Links& links) {
    for (const Certificate* one : links) {
        const auto soundOnly = isForSoundOnly(*one);
        if (!soundOnly) return AuthFault::BadChain;
        if (*soundOnly) return AuthFault::SoundOnly;
    }
    return AuthFault::None;
}

} // namespace

CastAnchors castAnchors(std::string_view extraRoot) {
    CastAnchors out;
    addAuthority(out.devices, CAST_ROOT_PEM);
    addAuthority(out.devices, EUREKA_ROOT_PEM);
    addAuthority(out.revocations, CAST_REVOCATION_ROOT_PEM);
    out.known = readRevocationList(base64Decode(KNOWN_REVOCATIONS_BASE64));
    if (!extraRoot.empty()) addAuthority(out.devices, extraRoot);
    return out;
}

bool isInForce(const RevocationList& list, const std::vector<Certificate>& roots, int64_t nowS) {
    const auto signer = readCertificate(list.signerCertificate);
    return signer && holdsAt(list.dates, nowS) &&
           findChain(*signer, CertificateUse::ListSigner, {}, roots, nowS).fault ==
               AuthFault::None &&
           signedBy(*signer, SignatureHash::Sha256, list.signedPart, list.signature);
}

AuthFault judgeDevice(const AuthEvidence& evidence, const CastAnchors& anchors) {
    AuthAnswer answer;
    const AuthFault unread = readAuthAnswer(evidence.answer, answer);
    if (unread != AuthFault::None) return unread;

    const auto link = readCertificate(evidence.linkCertificate);
    const auto device = readCertificate(answer.certificate);
    const auto between = readAll(answer.intermediates);
    if (!link || !device || !between) return AuthFault::Unreadable;

    const AuthFault stale = judgeLinkDates(link->dates, evidence.nowS);
    if (stale != AuthFault::None) return stale;
    const Bytes nonce(evidence.nonce.begin(), evidence.nonce.end());
    if (answer.nonce != nonce) return AuthFault::Nonce;

    const CertificateChain chain =
        findChain(*device, CertificateUse::Device, *between, anchors.devices, evidence.nowS);
    if (chain.fault != AuthFault::None) return chain.fault;
    if (isRevoked(chain.links, answer.revocations, anchors, evidence.nowS)) {
        return AuthFault::Revoked;
    }
    const AuthFault limited = judgePolicies(chain.links);
    if (limited != AuthFault::None) return limited;

    Bytes covered = nonce;
    covered.insert(covered.end(), link->der.begin(), link->der.end());
    return signedBy(*device, answer.hash, covered, answer.signature) ? AuthFault::None
                                                                     : AuthFault::Signature;
}

} // namespace satellite::cast
