// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/cast/ice_lite.h"

#include <algorithm>

namespace satellite::cast {

IceLite::IceLite(std::string_view localUfrag, std::string_view localPwd,
                 std::string_view remoteUfrag) noexcept {
    if (localUfrag.size() + 1 + remoteUfrag.size() <= expectedUsername_.size()) {
        std::copy(localUfrag.begin(), localUfrag.end(), expectedUsername_.data());
        expectedUsername_[localUfrag.size()] = ':';
        std::copy(remoteUfrag.begin(), remoteUfrag.end(),
                  expectedUsername_.data() + localUfrag.size() + 1);
        expectedUsernameLen_ = localUfrag.size() + 1 + remoteUfrag.size();
    }
    if (localPwd.size() <= localPwd_.size()) {
        std::copy(localPwd.begin(), localPwd.end(), localPwd_.data());
        localPwdLen_ = localPwd.size();
    }
}

IceLite::Outcome IceLite::onBindingRequest(std::span<const uint8_t> datagram,
                                           const screen::MediaAddress& from, uint64_t nowUs,
                                           std::span<uint8_t> responseOut) noexcept {
    Outcome out;
    if (expectedUsernameLen_ == 0 || localPwdLen_ == 0) return out;
    const std::optional<StunBindingRequest> req =
        parseStunBindingRequest(datagram, expectedUsername(), localPassword());
    if (!req) return out;

    out.valid = true;
    out.responseBytes =
        encodeStunBindingResponse(req->transactionId, from, localPassword(), responseOut);
    lastValidCheckUs_ = nowUs;

    // Nominate on USE-CANDIDATE, or follow a peer that migrates once nominated.
    const bool shouldAdopt = req->useCandidate || nominated_.has_value();
    if (shouldAdopt && (!nominated_ || *nominated_ != from)) {
        nominated_ = from;
        out.nominatedChanged = true;
    }
    return out;
}

bool IceLite::consentExpired(uint64_t nowUs) const noexcept {
    if (!lastValidCheckUs_) return false;
    return nowUs >= *lastValidCheckUs_ && nowUs - *lastValidCheckUs_ >= CONSENT_TIMEOUT_US;
}

std::optional<uint64_t> IceLite::consentDeadlineUs() const noexcept {
    if (!lastValidCheckUs_) return std::nullopt;
    return *lastValidCheckUs_ + CONSENT_TIMEOUT_US;
}

} // namespace satellite::cast
