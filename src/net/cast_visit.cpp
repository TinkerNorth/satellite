// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_visit.h"

#include <openssl/rand.h>

#include <algorithm>
#include <variant>

namespace satellite::cast {

CastVisit::CastVisit(screen::CastRef device, AnnouncedDevice where, const VisitHost& host,
                     std::string sender, uint8_t maxReconnectRetries)
    : device_(device), where_(std::move(where)), host_(host),
      session_(std::move(sender), maxReconnectRetries) {}

void CastVisit::tell(const CastEvent& event, TimeMs now) {
    now_ = now;
    next_.push_back(event);
    while (!next_.empty()) {
        for (const CastEvent& one : std::exchange(next_, {})) {
            for (const CastEffect& effect : session_.on(one, now)) {
                std::visit([this](const auto& what) { act(what); }, effect);
            }
        }
    }
}

void CastVisit::goOn(TimeMs now) {
    const std::vector<CastMessage> heard = link_.goOn(now);
    if (link_.isOpen() && !linked_) {
        linked_ = true;
        tell(LinkUp{}, now);
    }
    for (const CastMessage& message : heard) {
        if (linked_) tell(Heard{message}, now);
    }
    if (link_.isLost()) tell(LinkDown{}, now);
    if (now >= session_.wakeAt()) tell(TimePassed{}, now);
}

TimeMs CastVisit::wakeAt() const {
    if (link_.isLost() || link_.hasPending()) return now_;
    return std::min(session_.wakeAt(), link_.wakeAt());
}

// ---- What the session decides -------------------------------------------------------

void CastVisit::act(const OpenLink& /*open*/) { link_.open(where_.addresses, where_.port, now_); }

void CastVisit::act(const ChallengeDevice& /*challenge*/) {
    if (RAND_bytes(nonce_.data(), static_cast<int>(nonce_.size())) != 1) {
        // Without a number nobody can guess there is no proof, and so no link.
        next_.emplace_back(LinkDown{});
        return;
    }
    link_.say({std::string(FIRST_SENDER), std::string(PLATFORM), std::string(AUTH_NAMESPACE),
               encodeAuthChallenge(nonce_)});
}

void CastVisit::act(const JudgeProof& proof) {
    next_.emplace_back(ProofJudged{judgeDevice(
        {proof.answer, link_.certificate(), nonce_, host_.wallClockS()}, host_.anchors)});
}

void CastVisit::act(const Say& say) { link_.say(say.message); }

void CastVisit::act(const CloseLink& /*close*/) {
    link_.close();
    linked_ = false;
}

void CastVisit::act(const TakeOffer& taken) {
    host_.media.takeOffer(device_, {taken.offer, taken.sound, session_.display(),
                                    link_.ownAddress(), taken.audioTrack});
}

void CastVisit::act(const TakeCandidate& taken) {
    host_.media.takeCandidate(device_, taken.candidate);
}

void CastVisit::act(const SetStreamSound& set) { host_.media.setSound(device_, set.sound); }

void CastVisit::act(const DropStream& /*drop*/) { host_.media.drop(device_); }

void CastVisit::act(const ReportEnd& end) { ends_.push_back(end); }

} // namespace satellite::cast
