// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_life.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint64_t KNOCK_EVERY_US = 50'000;
constexpr uint64_t KNOCK_FOR_US = 5'000'000;
constexpr uint64_t UNOPENED_ENDS_US = 10'000'000;
constexpr uint64_t SILENCE_PAUSES_US = 2'000'000;
constexpr uint64_t SILENCE_ENDS_US = 10'000'000;
constexpr uint64_t IDLE_EVERY_US = 100'000;
constexpr uint32_t END_TIMES = 3;
constexpr uint64_t END_EVERY_US = 20'000;

constexpr uint32_t PATH_PROBES = 4;
constexpr uint64_t PATH_PROBE_EVERY_US = 250'000;
constexpr uint64_t PATH_PROBE_AGAIN_US = 5'000'000;

constexpr size_t UNPADDED_PROBE_BYTES = MEDIA_OVERHEAD_BYTES + PROBE_MIN_BYTES;

} // namespace

void StreamLife::sendProbe(size_t datagramBytes, LifeEffects& out) noexcept {
    LifeEffect effect;
    effect.kind = LifeEffectKind::SendProbe;
    effect.probeId = nextProbeId_++;
    effect.datagramBytes = static_cast<uint16_t>(datagramBytes);
    out.add(effect);
}

void StreamLife::startPathProbes(uint64_t atUs) noexcept {
    pathProbesSent_ = 0;
    probeDueUs_ = atUs;
}

bool StreamLife::pathProbesLeft() const noexcept {
    return picture_ && datagramLimit_ < MEDIA_DATAGRAM_MAX_BYTES && pathProbesSent_ < PATH_PROBES;
}

void StreamLife::tickOpening(uint64_t nowUs, LifeEffects& out) noexcept {
    if (nowUs < KNOCK_FOR_US && nowUs >= probeDueUs_) {
        sendProbe(UNPADDED_PROBE_BYTES, out);
        probeDueUs_ = nowUs + KNOCK_EVERY_US;
    }
}

void StreamLife::tickLive(uint64_t nowUs, LifeEffects& out) noexcept {
    if (pathProbesLeft() && nowUs >= probeDueUs_) {
        if (pathProbesSent_ == 0) firstPathProbeId_ = nextProbeId_;
        pathProbesSent_++;
        sendProbe(MEDIA_DATAGRAM_MAX_BYTES, out);
        probeDueUs_ = nowUs + PATH_PROBE_EVERY_US;
    }
    if (nowUs >= idleDueUs_) {
        LifeEffect effect;
        effect.kind = LifeEffectKind::SendIdle;
        effect.idleState = picture_ && blocked_ ? IDLE_STATE_BLOCKED : IDLE_STATE_UNCHANGED;
        out.add(effect);
        idleDueUs_ = nowUs + IDLE_EVERY_US;
    }
}

void StreamLife::tickEnding(uint64_t nowUs, LifeEffects& out) noexcept {
    if (nowUs < endDueUs_) return;
    LifeEffect effect;
    effect.kind = LifeEffectKind::SendEnd;
    effect.reason = reason_;
    out.add(effect);
    endDueUs_ = nowUs + END_EVERY_US;
    if (--endsLeft_ > 0) return;
    state_ = LifeState::Ended;
    effect.kind = LifeEffectKind::Closed;
    out.add(effect);
}

LifeEffects StreamLife::tick(uint64_t nowUs) noexcept {
    LifeEffects out;
    switch (state_) {
    case LifeState::Opening:
        if (nowUs >= UNOPENED_ENDS_US) return end(EndReason::ViewerLost, nowUs);
        tickOpening(nowUs, out);
        break;
    case LifeState::Live:
        if (nowUs - heardUs_ >= SILENCE_PAUSES_US) {
            state_ = LifeState::Paused;
            LifeEffect effect;
            effect.kind = LifeEffectKind::PauseMedia;
            out.add(effect);
            break;
        }
        tickLive(nowUs, out);
        break;
    case LifeState::Paused:
        if (nowUs - heardUs_ >= SILENCE_ENDS_US) return end(EndReason::ViewerLost, nowUs);
        break;
    case LifeState::Ending:
        tickEnding(nowUs, out);
        break;
    case LifeState::Ended:
        break;
    }
    return out;
}

LifeEffects StreamLife::onDatagram(uint64_t nowUs) noexcept {
    LifeEffects out;
    if (!accepts()) return out;
    heardUs_ = nowUs;
    if (state_ == LifeState::Live) return out;
    if (state_ == LifeState::Opening) startPathProbes(nowUs);
    state_ = LifeState::Live;
    idleDueUs_ = nowUs + frameIntervalUs_;
    LifeEffect effect;
    effect.kind = LifeEffectKind::StartMedia;
    out.add(effect);
    return out;
}

void StreamLife::onProbeAck(const ProbeAckMessage& ack) noexcept {
    if (!accepts() || ack.datagramBytes > MEDIA_DATAGRAM_MAX_BYTES) return;
    // Only an answer to this series: one from before a fall back says nothing now.
    const auto index = static_cast<uint16_t>(ack.probeId - firstPathProbeId_);
    if (index >= pathProbesSent_) return;
    datagramLimit_ = std::max<uint32_t>(datagramLimit_, ack.datagramBytes);
}

void StreamLife::onLargeDatagramsVanish(uint64_t nowUs) noexcept {
    if (datagramLimit_ <= MEDIA_DATAGRAM_START_BYTES) return;
    datagramLimit_ = MEDIA_DATAGRAM_START_BYTES;
    startPathProbes(nowUs + PATH_PROBE_AGAIN_US);
}

void StreamLife::onFrameSent(uint64_t nowUs) noexcept { idleDueUs_ = nowUs + frameIntervalUs_; }

void StreamLife::setPicture(bool picture, uint32_t frameIntervalUs, uint64_t nowUs) noexcept {
    if (picture && !picture_) {
        frameIntervalUs_ = frameIntervalUs;
        idleDueUs_ = nowUs + frameIntervalUs_;
        if (state_ != LifeState::Opening) startPathProbes(nowUs);
    }
    picture_ = picture;
}

LifeEffects StreamLife::end(EndReason reason, uint64_t nowUs) noexcept {
    LifeEffects out;
    if (!accepts()) return out;
    state_ = LifeState::Ending;
    reason_ = reason;
    endsLeft_ = END_TIMES;
    endDueUs_ = nowUs;
    tickEnding(nowUs, out);
    return out;
}

std::optional<uint64_t> StreamLife::nextDueUs() const noexcept {
    switch (state_) {
    case LifeState::Opening:
        return probeDueUs_ < KNOCK_FOR_US ? probeDueUs_ : UNOPENED_ENDS_US;
    case LifeState::Live: {
        uint64_t due = std::min(heardUs_ + SILENCE_PAUSES_US, idleDueUs_);
        if (pathProbesLeft()) due = std::min(due, probeDueUs_);
        return due;
    }
    case LifeState::Paused:
        return heardUs_ + SILENCE_ENDS_US;
    case LifeState::Ending:
        return endDueUs_;
    case LifeState::Ended:
        break;
    }
    return std::nullopt;
}

} // namespace satellite::screen
