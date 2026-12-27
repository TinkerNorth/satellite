// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/stream_life.h"

#include <algorithm>

namespace satellite::screen {

namespace {

constexpr uint64_t KNOCK_EVERY_US = 50'000;
constexpr uint64_t KNOCK_FOR_US = 5'000'000;
constexpr uint64_t UNOPENED_ENDS_US = 10'000'000;
constexpr uint64_t IDLE_EVERY_US = 100'000;
constexpr uint32_t END_TIMES = 3;
constexpr uint64_t END_EVERY_US = 20'000;

constexpr uint32_t PATH_PROBES = 4;
constexpr uint64_t PATH_PROBE_EVERY_US = 250'000;
constexpr uint64_t PATH_PROBE_AGAIN_US = 5'000'000;
constexpr uint64_t PATH_PROBE_LONGEST_US = 60'000'000;

// Multi-step PMTUD probe ladder: try full Ethernet MTU (1472) first, then step down
// through PPPoE (1464), VPN/WireGuard (1392), and IPv6 minimum (1280) on subsequent
// retry series before cycling back to detect path MTU increases.
constexpr uint32_t PATH_PROBE_SIZES[] = {MEDIA_DATAGRAM_MAX_BYTES, 1464U, 1392U, 1280U};
constexpr size_t PATH_PROBE_STEP_COUNT = sizeof(PATH_PROBE_SIZES) / sizeof(PATH_PROBE_SIZES[0]);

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
    pathProbeSeries_ = 0;
    probesAgainUs_ = PATH_PROBE_AGAIN_US;
    probeDueUs_ = atUs;
}

bool StreamLife::probesPath() const noexcept {
    return picture_ && datagramLimit_ < MEDIA_DATAGRAM_MAX_BYTES;
}

void StreamLife::tickOpening(uint64_t nowUs, LifeEffects& out) noexcept {
    if (nowUs >= KNOCK_FOR_US) {
        // The last knock may be due just before this and its thread wake just after:
        // left as it was, that time would be past for ever.
        probeDueUs_ = UNOPENED_ENDS_US;
    } else if (nowUs >= probeDueUs_) {
        sendProbe(UNPADDED_PROBE_BYTES, out);
        probeDueUs_ = nowUs + KNOCK_EVERY_US;
    }
}

void StreamLife::tickLive(uint64_t nowUs, LifeEffects& out) noexcept {
    if (probesPath() && nowUs >= probeDueUs_) {
        if (pathProbesSent_ == PATH_PROBES) {
            pathProbesSent_ = 0; // none of them was answered
            pathProbeSeries_++;
        }
        if (pathProbesSent_ == 0) firstPathProbeId_ = nextProbeId_;
        lastPathProbeId_ = nextProbeId_;
        pathProbesSent_++;
        size_t probeSize = PATH_PROBE_SIZES[pathProbeSeries_ % PATH_PROBE_STEP_COUNT];
        // Never probe smaller than or equal to the already-proven datagram limit.
        if (probeSize <= datagramLimit_) probeSize = MEDIA_DATAGRAM_MAX_BYTES;
        sendProbe(probeSize, out);
        probeDueUs_ = nowUs + PATH_PROBE_EVERY_US;
        if (pathProbesSent_ == PATH_PROBES) {
            probeDueUs_ = nowUs + probesAgainUs_;
            probesAgainUs_ = std::min(probesAgainUs_ * 2, PATH_PROBE_LONGEST_US);
        }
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
        if (nowUs >= heardUs_ && nowUs - heardUs_ >= silence_.pausesUs) {
            state_ = LifeState::Paused;
            LifeEffect effect;
            effect.kind = LifeEffectKind::PauseMedia;
            out.add(effect);
            break;
        }
        tickLive(nowUs, out);
        break;
    case LifeState::Paused:
        if (nowUs >= heardUs_ && nowUs - heardUs_ >= silence_.endsUs) {
            return end(EndReason::ViewerLost, nowUs);
        }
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
    if (state_ == LifeState::Paused) startMedia(nowUs, out);
    return out;
}

void StreamLife::startMedia(uint64_t nowUs, LifeEffects& out) noexcept {
    state_ = LifeState::Live;
    idleDueUs_ = nowUs + frameIntervalUs_;
    LifeEffect effect;
    effect.kind = LifeEffectKind::StartMedia;
    out.add(effect);
}

LifeEffects StreamLife::onProven(uint64_t nowUs) noexcept {
    LifeEffects out;
    if (!accepts()) return out;
    // What the path to another address carried says nothing about this one.
    datagramLimit_ = MEDIA_DATAGRAM_START_BYTES;
    startPathProbes(nowUs);
    if (state_ == LifeState::Opening) startMedia(nowUs, out);
    return out;
}

void StreamLife::onProbeAck(uint16_t probeId, uint16_t datagramBytes) noexcept {
    if (!accepts() || datagramBytes > MEDIA_DATAGRAM_MAX_BYTES || pathProbesSent_ == 0) return;
    // Only an answer to this series: one from before a fall back says nothing now.
    const auto index = static_cast<uint16_t>(probeId - firstPathProbeId_);
    if (index > static_cast<uint16_t>(lastPathProbeId_ - firstPathProbeId_)) return;
    datagramLimit_ = std::max<uint32_t>(datagramLimit_, datagramBytes);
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
    if (state_ == LifeState::Opening) {
        state_ = LifeState::Ended;
        LifeEffect effect;
        effect.kind = LifeEffectKind::Closed;
        effect.reason = reason;
        out.add(effect);
        return out;
    }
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
        uint64_t due = std::min(heardUs_ + silence_.pausesUs, idleDueUs_);
        if (probesPath()) due = std::min(due, probeDueUs_);
        return due;
    }
    case LifeState::Paused:
        return heardUs_ + silence_.endsUs;
    case LifeState::Ending:
        return endDueUs_;
    case LifeState::Ended:
        break;
    }
    return std::nullopt;
}

} // namespace satellite::screen
