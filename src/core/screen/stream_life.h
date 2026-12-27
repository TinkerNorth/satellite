// SPDX-License-Identifier: LGPL-3.0-or-later

// One stream from its offer to its last END (docs/contract.md, "Opening", "Path
// size", "Quiet and silence", "Ending"). Events in, effects out; the owner holds
// the socket and calls tick at nextDueUs. Time is microseconds of the host's
// stream clock, which starts when the stream is made.
#pragma once

#include "core/screen/effect_list.h"
#include "core/screen/media_wire.h"
#include "core/screen/proven_address.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace satellite::screen {

enum class LifeState : uint8_t {
    Opening, // offered; no address is proven yet
    Live,
    Paused, // the viewer went silent: nothing is encoded or sent for it
    Ending, // END is on its way out and nothing is accepted
    Ended,
};

enum class LifeEffectKind : uint8_t {
    SendProbe,  // probeId, datagramBytes
    StartMedia, // the picture starts at a keyframe
    PauseMedia,
    SendIdle, // idleState
    SendEnd,  // reason
    Closed,   // reason: the stream can be forgotten
};

struct LifeEffect {
    LifeEffectKind kind = LifeEffectKind::Closed;
    uint16_t probeId = 0;
    uint16_t datagramBytes = 0;
    uint8_t idleState = IDLE_STATE_UNCHANGED;
    EndReason reason = EndReason::None;
};

using LifeEffects = EffectList<LifeEffect, 4>;

// The contract's: how long a viewer is silent before it is sent nothing, and before
// its stream ends.
struct SilenceLimits {
    uint64_t pausesUs = 2'000'000;
    uint64_t endsUs = 10'000'000;
};

class StreamLife {
  public:
    StreamLife(bool picture, uint32_t frameIntervalUs, SilenceLimits silence = {}) noexcept
        : silence_(silence), frameIntervalUs_(frameIntervalUs), picture_(picture) {}

    LifeEffects tick(uint64_t nowUs) noexcept;
    // An authenticated datagram arrived, whatever is in it: from the proven address, once
    // there is one.
    LifeEffects onDatagram(uint64_t nowUs) noexcept;
    // The stream has a proven address, its first or another one.
    LifeEffects onProven(uint64_t nowUs) noexcept;
    // So much of a padded PROBE arrived at the proven address.
    void onProbeAck(uint16_t probeId, uint16_t datagramBytes) noexcept;
    // SendController::largeDatagramsVanish turned true.
    void onLargeDatagramsVanish(uint64_t nowUs) noexcept;
    void onFrameSent(uint64_t nowUs) noexcept;
    // `frameIntervalUs` is for a stream that gains a picture.
    void setPicture(bool picture, uint32_t frameIntervalUs, uint64_t nowUs) noexcept;
    // The PC shows a screen that cannot be captured, or one that can again.
    void setPictureBlocked(bool blocked) noexcept { blocked_ = blocked; }
    // The first reason stands; a stream that is ending already ignores another. One
    // that never had a proven address is closed at once: there is nobody to tell.
    LifeEffects end(EndReason reason, uint64_t nowUs) noexcept;

    LifeState state() const noexcept { return state_; }
    bool accepts() const noexcept {
        return state_ != LifeState::Ending && state_ != LifeState::Ended;
    }
    uint32_t datagramLimit() const noexcept { return datagramLimit_; }
    // For a PROBE that answers another address and is no step of this life.
    uint16_t takeProbeId() noexcept { return nextProbeId_++; }
    // When tick has something to do next; nothing once the stream ended.
    std::optional<uint64_t> nextDueUs() const noexcept;

  private:
    void tickOpening(uint64_t nowUs, LifeEffects& out) noexcept;
    void tickLive(uint64_t nowUs, LifeEffects& out) noexcept;
    void tickEnding(uint64_t nowUs, LifeEffects& out) noexcept;
    void sendProbe(size_t datagramBytes, LifeEffects& out) noexcept;
    void startMedia(uint64_t nowUs, LifeEffects& out) noexcept;
    void startPathProbes(uint64_t atUs) noexcept;
    bool probesPath() const noexcept;

    SilenceLimits silence_;
    uint64_t heardUs_ = 0;
    uint64_t probeDueUs_ = 0;
    uint64_t probesAgainUs_ = 0; // how long after a series that none answered
    uint64_t idleDueUs_ = 0;
    uint64_t endDueUs_ = 0;
    uint32_t frameIntervalUs_;
    uint32_t datagramLimit_ = MEDIA_DATAGRAM_START_BYTES;
    uint32_t endsLeft_ = 0;
    uint32_t pathProbesSent_ = 0;
    uint32_t pathProbeSeries_ = 0;
    uint16_t nextProbeId_ = 0; // the next PROBE's, whoever sends it: see takeProbeId
    uint16_t firstPathProbeId_ = 0;
    uint16_t lastPathProbeId_ = 0;
    LifeState state_ = LifeState::Opening;
    EndReason reason_ = EndReason::None;
    bool picture_;
    bool blocked_ = false;
};

} // namespace satellite::screen
