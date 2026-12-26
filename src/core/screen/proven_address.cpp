// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/proven_address.h"

#include <algorithm>

namespace satellite::screen {

bool ProvenAddress::onDatagram(const MediaAddress& from, size_t bytes, uint64_t nowUs) noexcept {
    if (proven_ == from) return false;
    if (!other_ || other_->address != from) other_ = Other{from, 0, 0};
    other_->cameBytes += bytes;
    if (other_->cameBytes < other_->wentBytes + UNPADDED_PROBE_BYTES) return false;
    // Whatever the number of addresses: this is what bounds the open tokens.
    if (answeredUs_ && nowUs - *answeredUs_ < PROBE_EVERY_US) return false;
    answeredUs_ = nowUs;
    other_->wentBytes += UNPADDED_PROBE_BYTES;
    return true;
}

void ProvenAddress::onProbeSent(const MediaAddress& to, const ProbeMessage& probe,
                                size_t datagramBytes, uint64_t nowUs) noexcept {
    tokens_[nextToken_] = {
        probe.token, to, nowUs, probe.probeId, static_cast<uint16_t>(datagramBytes), true};
    nextToken_ = (nextToken_ + 1) % TOKENS;
}

std::optional<ProvenAddress::Proof> ProvenAddress::onProbeAck(const MediaAddress& from,
                                                              const ProbeAckMessage& ack,
                                                              uint64_t nowUs) noexcept {
    for (Token& token : tokens_) {
        if (!token.open || token.value != ack.token || token.to != from) continue;
        if (nowUs - token.sentUs > TOKEN_LASTS_US) return std::nullopt;
        token.open = false;
        const bool moved = proven_ != from;
        if (moved) {
            proven_ = from;
            other_.reset();
        }
        return Proof{moved, token.probeId, std::min(ack.datagramBytes, token.datagramBytes),
                     static_cast<uint32_t>(nowUs - token.sentUs)};
    }
    return std::nullopt;
}

} // namespace satellite::screen
