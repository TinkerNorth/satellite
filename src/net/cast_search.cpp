// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_search.h"

#include <algorithm>
#include <utility>

namespace satellite::cast {

namespace {

// A picker reads the list every two seconds; one that is late once loses nothing.
constexpr TimeMs SEARCH_LASTS = 6 * SECOND;
constexpr TimeMs LOOK_AGAIN_AFTER = 5 * SECOND; // at the interfaces
constexpr TimeMs TRY_AGAIN_AFTER = 5 * SECOND;
// Whoever talks without end does not keep this thread from everything else: what is left
// waits in the socket, which is ready again at once.
constexpr int PACKETS_PER_TURN = 64;

} // namespace

CastSearcher::CastSearcher(CastSearchSetup setup, uint32_t seed)
    : setup_(std::move(setup)), directory_(setup_.loopback, seed), querier_(setup_.port) {}

void CastSearcher::askedFor(TimeMs now) {
    const bool anew = now >= until_;
    until_ = now + SEARCH_LASTS;
    if (!isLooking()) return;
    bool moved = false;
    if (now - lookedAt_ >= LOOK_AGAIN_AFTER) {
        lookedAt_ = now;
        moved = querier_.moveTo(setup_.where());
    }
    if (anew || moved || blocked_) directory_.lookAgain(now);
}

void CastSearcher::goOn(TimeMs now, bool busy) {
    busy_ = busy;
    wanted_ = busy || now < until_;
    if (!wanted_ && isLooking()) end();
    if (wanted_ && !isLooking() && now >= tryAgainAt_) begin(now);
    if (isLooking()) hear(now);
    ask(directory_.questions(now));
}

void CastSearcher::begin(TimeMs now) {
    lookedAt_ = now;
    blocked_ = !querier_.open(setup_.where());
    if (blocked_) {
        tryAgainAt_ = now + TRY_AGAIN_AFTER;
    } else {
        directory_.begin(now);
    }
}

void CastSearcher::end() {
    querier_.close();
    directory_.rest();
}

void CastSearcher::hear(TimeMs now) {
    for (int i = 0; i < PACKETS_PER_TURN; i++) {
        const auto packet = querier_.hear();
        if (!packet) break;
        directory_.hear(*packet, now);
    }
    if (isLooking()) return;
    // It failed too often to be of any use.
    end();
    tryAgainAt_ = now + TRY_AGAIN_AFTER;
}

void CastSearcher::ask(const std::vector<mdns::Packet>& questions) {
    if (questions.empty()) return;
    blocked_ = true;
    for (const mdns::Packet& question : questions) {
        if (querier_.ask(question)) blocked_ = false;
    }
}

TimeMs CastSearcher::wakeAt() const {
    TimeMs at = directory_.wakeAt();
    if (!wanted_) return at;
    if (!busy_) at = std::min(at, until_);
    if (!isLooking()) at = std::min(at, tryAgainAt_);
    return at;
}

std::optional<net::SocketWatch> CastSearcher::watch() const {
    if (!isLooking()) return std::nullopt;
    return net::SocketWatch{querier_.socket()};
}

} // namespace satellite::cast
