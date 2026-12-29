// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/session/backend_feedback_router.h"

namespace satellite::session {

namespace {
bool testHolds(const Controller& ctrl, satellite::FeedbackLane lane) noexcept {
    return (ctrl.testHeldLanes & satellite::feedbackLaneBit(lane)) != 0;
}
} // namespace

void FeedbackHotState::reset(uint32_t newGen) noexcept {
    testHeldLanes.store(0, std::memory_order_relaxed);
    lastGameOutput.store(0, std::memory_order_relaxed);
    playerLedsPacked.store(0, std::memory_order_relaxed);
    micLedPacked.store(0, std::memory_order_relaxed);
    lightbarPacked.store(0, std::memory_order_relaxed);
    rumbleMotors.store(0, std::memory_order_relaxed);
    rumbleCount.store(0, std::memory_order_relaxed);
    rumbleAtMs.store(0, std::memory_order_relaxed);
    lightbarCount.store(0, std::memory_order_relaxed);
    lightbarAtMs.store(0, std::memory_order_relaxed);
    triggerCount.store(0, std::memory_order_relaxed);
    triggerAtMs.store(0, std::memory_order_relaxed);
    playerLedsCount.store(0, std::memory_order_relaxed);
    playerLedsAtMs.store(0, std::memory_order_relaxed);
    micLedCount.store(0, std::memory_order_relaxed);
    micLedAtMs.store(0, std::memory_order_relaxed);
    lastGameOutputAtMs.store(0, std::memory_order_relaxed);
    uint32_t seq = triggerSeq.load(std::memory_order_relaxed);
    if ((seq & 1U) != 0U) seq++;
    triggerSeq.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    triggerValid = false;
    triggers = TriggerEffectsReport{};
    triggerSeq.store(seq + 2U, std::memory_order_release);
    gen.store(newGen, std::memory_order_release);
}

bool FeedbackHotState::updateTriggers(const TriggerEffectsReport& report) noexcept {
    uint32_t seq = triggerSeq.load(std::memory_order_acquire);
    for (;;) {
        if ((seq & 1U) != 0U) {
            std::this_thread::yield();
            seq = triggerSeq.load(std::memory_order_acquire);
            continue;
        }
        if (triggerSeq.compare_exchange_weak(seq, seq + 1U, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            break;
        }
    }
    const bool unchanged = triggerValid && triggers == report;
    if (!unchanged) {
        triggers = report;
        triggerValid = true;
    }
    triggerSeq.store(seq + 2U, std::memory_order_release);
    return !unchanged;
}

bool FeedbackHotState::readTriggers(TriggerEffectsReport& out, bool& outValid) const noexcept {
    for (int attempt = 0; attempt < 32; attempt++) {
        const uint32_t before = triggerSeq.load(std::memory_order_acquire);
        if ((before & 1U) != 0U) {
            std::this_thread::yield();
            continue;
        }
        outValid = triggerValid;
        out = triggers;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (triggerSeq.load(std::memory_order_relaxed) == before) return true;
    }
    return false;
}

void BackendFeedbackRouter::clearHidMotors(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    hidMotors_[serial].store(0, std::memory_order_release);
}

void BackendFeedbackRouter::resetHotForSerial(uint32_t serial, uint32_t plugGen) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    RumbleHotState& st = rumbleHot_[serial];
    st.hidLevel.store(0, std::memory_order_relaxed);
    st.hapticPacked.store(0, std::memory_order_relaxed);
    st.lastSentPacked.store(0, std::memory_order_relaxed);
    st.hapticSentMs.store(0, std::memory_order_relaxed);
    st.lastSentMs.store(0, std::memory_order_relaxed);
    st.gen.store(plugGen, std::memory_order_release);
    feedbackHot_[serial].reset(plugGen);
}

void BackendFeedbackRouter::installExternalFeedback(uint32_t serial,
                                                    const ExternalGamepadFeedback* fb) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    externalFeedback_[serial].store(fb, std::memory_order_release);
}

void BackendFeedbackRouter::detachExternalFeedback(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    externalFeedback_[serial].store(nullptr, std::memory_order_seq_cst);
    while (externalFeedbackInFlight_[serial].load(std::memory_order_seq_cst) != 0U) {
        std::this_thread::yield();
    }
}

uint32_t BackendFeedbackRouter::hotMs(std::chrono::steady_clock::time_point now) const noexcept {
    const int64_t delta =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - startedAt_).count();
    const uint64_t shifted = (delta > 0 ? static_cast<uint64_t>(delta) : 0ULL) + 1ULL;
    return static_cast<uint32_t>(std::min<uint64_t>(shifted, uint64_t{RUMBLE_EXP_MAX_FINITE}));
}

template <typename EmitFn>
bool BackendFeedbackRouter::drainRumbleTx(RumbleHotState& st, uint32_t gen, bool fromHid,
                                          uint16_t requestedDurationMs, bool force, EmitFn&& emit) {
    bool pendingForce = force;
    bool pendingFromHid = fromHid;
    uint16_t pendingDuration = requestedDurationMs;

    uint32_t cur = st.txState.load(std::memory_order_acquire);
    for (;;) {
        if ((cur & RUMBLE_TX_EMITTING) == 0U) {
            if (st.txState.compare_exchange_weak(cur, RUMBLE_TX_EMITTING, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
                break;
            }
        } else {
            uint32_t next = cur | RUMBLE_TX_DIRTY;
            if (force) next |= RUMBLE_TX_FORCE;
            if (fromHid) {
                next = (next & 0x0000FFFFU) | RUMBLE_TX_FROM_HID |
                       (static_cast<uint32_t>(requestedDurationMs) << RUMBLE_TX_DUR_SHIFT);
            }
            if (st.txState.compare_exchange_weak(cur, next, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
                return false;
            }
        }
    }

    bool sentAny = false;
    for (;;) {
        if (st.gen.load(std::memory_order_acquire) == gen) {
            const auto now = std::chrono::steady_clock::now();
            const uint32_t nowMs = hotMs(now);
            const uint32_t hidPacked = st.hidLevel.load(std::memory_order_acquire);
            const uint64_t hapPacked = st.hapticPacked.load(std::memory_order_acquire);
            const auto hapExp = static_cast<uint32_t>(hapPacked >> 32U);
            const uint32_t hapMotors =
                (hapExp != 0U && nowMs < hapExp) ? static_cast<uint32_t>(hapPacked) : 0U;

            const uint16_t strong =
                std::max(static_cast<uint16_t>(hidPacked), static_cast<uint16_t>(hapMotors));
            const uint16_t weak = std::max(static_cast<uint16_t>(hidPacked >> 16U),
                                           static_cast<uint16_t>(hapMotors >> 16U));
            const uint32_t mixedPacked =
                static_cast<uint32_t>(strong) | (static_cast<uint32_t>(weak) << 16U);

            const uint16_t wireDurationMs =
                pendingFromHid
                    ? pendingDuration
                    : (hidPacked != 0U ? RUMBLE_WIRE_DURATION_MS
                                       : satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS);

            bool effectiveForce = pendingForce;
            if (!pendingFromHid && hapMotors != 0U) {
                const uint32_t lastHapSent = st.hapticSentMs.load(std::memory_order_relaxed);
                if (lastHapSent == 0U ||
                    (nowMs >= lastHapSent &&
                     (nowMs - lastHapSent) >= satellite::audio::HAPTIC_RUMBLE_REFRESH_MS)) {
                    effectiveForce = true;
                }
            }

            const uint64_t lastPacked = st.lastSentPacked.load(std::memory_order_relaxed);
            const auto lastExp = static_cast<uint32_t>(lastPacked >> 32U);
            const auto lastMotors = static_cast<uint32_t>(lastPacked);
            const bool lastValid = (lastExp != 0U);
            const bool lastExpired =
                lastValid && lastExp != RUMBLE_EXP_INFINITE && nowMs >= lastExp;
            const bool sameAsLast = lastValid && !lastExpired && lastMotors == mixedPacked;

            if (effectiveForce || !sameAsLast) {
                const uint32_t newExp =
                    (wireDurationMs == 0U)
                        ? RUMBLE_EXP_INFINITE
                        : static_cast<uint32_t>(std::min<uint64_t>(
                              uint64_t{nowMs} + wireDurationMs, uint64_t{RUMBLE_EXP_MAX_FINITE}));
                st.lastSentPacked.store(packTimedMotors(mixedPacked, newExp),
                                        std::memory_order_release);
                st.lastSentMs.store(nowMs, std::memory_order_release);
                if (!pendingFromHid) st.hapticSentMs.store(nowMs, std::memory_order_release);

                RumbleReport stamped;
                stamped.strongMagnitude = strong;
                stamped.weakMagnitude = weak;
                stamped.durationMs = wireDurationMs;
                emit(stamped, now);
                sentAny = true;
            }
        }

        uint32_t releaseCur = st.txState.load(std::memory_order_acquire);
        if ((releaseCur & RUMBLE_TX_DIRTY) == 0U) {
            if (st.txState.compare_exchange_strong(releaseCur, 0U, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
                break;
            }
        }
        const uint32_t consumed =
            st.txState.exchange(RUMBLE_TX_EMITTING, std::memory_order_acq_rel);
        pendingForce = (consumed & RUMBLE_TX_FORCE) != 0U;
        pendingFromHid = (consumed & RUMBLE_TX_FROM_HID) != 0U;
        pendingDuration = static_cast<uint16_t>(consumed >> RUMBLE_TX_DUR_SHIFT);
    }
    return sentAny;
}

void BackendFeedbackRouter::handleRumbleFromBackend(uint32_t serial, const RumbleReport& report,
                                                    uint16_t wireDurationMs) {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    {
        externalFeedbackInFlight_[serial].fetch_add(1U, std::memory_order_seq_cst);
        const ExternalGamepadFeedback* const ext =
            externalFeedback_[serial].load(std::memory_order_seq_cst);
        if (ext != nullptr) {
            if (ext->onRumble != nullptr) ext->onRumble(ext->user, serial, report);
            externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
            return;
        }
        externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
    }
    const uint32_t packed = packMotors(report);
    hidMotors_[serial].store(packed, std::memory_order_release);

    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return;

    FeedbackHotState& fb = feedbackHot_[serial];
    if (fb.gen.load(std::memory_order_acquire) == target.gen) {
        const int64_t atMs = wallClockMs();
        fb.rumbleMotors.store(packed, std::memory_order_relaxed);
        fb.rumbleAtMs.store(atMs, std::memory_order_relaxed);
        fb.rumbleCount.fetch_add(1, std::memory_order_relaxed);
        fb.lastGameOutput.store(static_cast<uint8_t>(GameOutputKind::Rumble),
                                std::memory_order_relaxed);
        fb.lastGameOutputAtMs.store(atMs, std::memory_order_release);
    }

    const size_t participant = rxBackendParticipant(serial);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) {
            RumbleHotState& st = rumbleHot_[serial];
            if (st.gen.load(std::memory_order_acquire) == target.gen) {
                st.hidLevel.store(packed, std::memory_order_release);
                (void)drainRumbleTx(
                    st, target.gen, /*fromHid=*/true, wireDurationMs, /*force=*/false,
                    [&](const RumbleReport& stamped, std::chrono::steady_clock::time_point) {
                        client_.sendRumbleEndpoint(to, ctrlIdx, stamped);
                    });
            }
        }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void BackendFeedbackRouter::handleLightbarFromBackend(uint32_t serial, uint8_t r, uint8_t g,
                                                      uint8_t b) {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    {
        externalFeedbackInFlight_[serial].fetch_add(1U, std::memory_order_seq_cst);
        const ExternalGamepadFeedback* const ext =
            externalFeedback_[serial].load(std::memory_order_seq_cst);
        if (ext != nullptr) {
            if (ext->onLightbar != nullptr) ext->onLightbar(ext->user, serial, r, g, b);
            externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
            return;
        }
        externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
    }
    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return;

    FeedbackHotState& fb = feedbackHot_[serial];
    if (fb.gen.load(std::memory_order_acquire) != target.gen) return;

    const int64_t atMs = wallClockMs();
    fb.lightbarAtMs.store(atMs, std::memory_order_relaxed);
    fb.lightbarCount.fetch_add(1, std::memory_order_relaxed);
    fb.lastGameOutput.store(static_cast<uint8_t>(GameOutputKind::Lightbar),
                            std::memory_order_relaxed);
    fb.lastGameOutputAtMs.store(atMs, std::memory_order_release);

    const uint32_t packed = 0x01000000U | (static_cast<uint32_t>(r) << 16U) |
                            (static_cast<uint32_t>(g) << 8U) | static_cast<uint32_t>(b);
    if (fb.lightbarPacked.exchange(packed, std::memory_order_acq_rel) == packed) return;
    if ((fb.testHeldLanes.load(std::memory_order_acquire) &
         satellite::feedbackLaneBit(satellite::FeedbackLane::Lightbar)) != 0) {
        return;
    }
    if ((target.caps & CAP_LIGHTBAR) == 0) return;

    const size_t participant = rxBackendParticipant(serial);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) { client_.sendLightbarEndpoint(to, ctrlIdx, r, g, b); }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void BackendFeedbackRouter::handleTriggerEffectsFromBackend(uint32_t serial,
                                                            const TriggerEffectsReport& report) {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    {
        externalFeedbackInFlight_[serial].fetch_add(1U, std::memory_order_seq_cst);
        const ExternalGamepadFeedback* const ext =
            externalFeedback_[serial].load(std::memory_order_seq_cst);
        if (ext != nullptr) {
            if (ext->onTriggerEffects != nullptr) ext->onTriggerEffects(ext->user, serial, report);
            externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
            return;
        }
        externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
    }
    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return;

    FeedbackHotState& fb = feedbackHot_[serial];
    if (fb.gen.load(std::memory_order_acquire) != target.gen) return;

    const int64_t atMs = wallClockMs();
    fb.triggerAtMs.store(atMs, std::memory_order_relaxed);
    fb.triggerCount.fetch_add(1, std::memory_order_relaxed);
    fb.lastGameOutput.store(static_cast<uint8_t>(GameOutputKind::TriggerEffects),
                            std::memory_order_relaxed);
    fb.lastGameOutputAtMs.store(atMs, std::memory_order_release);

    if (!fb.updateTriggers(report)) return;
    if ((fb.testHeldLanes.load(std::memory_order_acquire) &
         satellite::feedbackLaneBit(satellite::FeedbackLane::TriggerEffects)) != 0) {
        return;
    }
    if ((target.caps & CAP_TRIGGER_EFFECTS) == 0) return;

    const size_t participant = rxBackendParticipant(serial);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) {
            client_.sendTriggerEffectsEndpoint(to, ctrlIdx, report);
        }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void BackendFeedbackRouter::handlePlayerLedsFromBackend(uint32_t serial, uint8_t ledMask) {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    {
        externalFeedbackInFlight_[serial].fetch_add(1U, std::memory_order_seq_cst);
        const ExternalGamepadFeedback* const ext =
            externalFeedback_[serial].load(std::memory_order_seq_cst);
        if (ext != nullptr) {
            if (ext->onPlayerLeds != nullptr) ext->onPlayerLeds(ext->user, serial, ledMask);
            externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
            return;
        }
        externalFeedbackInFlight_[serial].fetch_sub(1U, std::memory_order_seq_cst);
    }
    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return;

    FeedbackHotState& fb = feedbackHot_[serial];
    if (fb.gen.load(std::memory_order_acquire) != target.gen) return;

    const int64_t atMs = wallClockMs();
    fb.playerLedsAtMs.store(atMs, std::memory_order_relaxed);
    fb.playerLedsCount.fetch_add(1, std::memory_order_relaxed);
    fb.lastGameOutput.store(static_cast<uint8_t>(GameOutputKind::PlayerLeds),
                            std::memory_order_relaxed);
    fb.lastGameOutputAtMs.store(atMs, std::memory_order_release);

    const auto packed = static_cast<uint16_t>(0x0100U | ledMask);
    if (fb.playerLedsPacked.exchange(packed, std::memory_order_acq_rel) == packed) return;
    if ((fb.testHeldLanes.load(std::memory_order_acquire) &
         satellite::feedbackLaneBit(satellite::FeedbackLane::PlayerLeds)) != 0) {
        return;
    }
    if ((target.caps & CAP_PLAYER_LEDS) == 0) return;

    const size_t participant = rxBackendParticipant(serial);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) { client_.sendPlayerLedsEndpoint(to, ctrlIdx, ledMask); }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void BackendFeedbackRouter::handleMicLedFromBackend(uint32_t serial, uint8_t state) {
    if (state >= MIC_LED_STATE_COUNT) return;
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    AudioTarget target;
    if (!readAudioTarget(hot_, serial, target)) return;

    FeedbackHotState& fb = feedbackHot_[serial];
    if (fb.gen.load(std::memory_order_acquire) != target.gen) return;

    const int64_t atMs = wallClockMs();
    fb.micLedAtMs.store(atMs, std::memory_order_relaxed);
    fb.micLedCount.fetch_add(1, std::memory_order_relaxed);
    fb.lastGameOutput.store(static_cast<uint8_t>(GameOutputKind::MicLed),
                            std::memory_order_relaxed);
    fb.lastGameOutputAtMs.store(atMs, std::memory_order_release);

    const auto packed = static_cast<uint16_t>(0x0100U | state);
    if (fb.micLedPacked.exchange(packed, std::memory_order_acq_rel) == packed) return;
    if ((target.caps & CAP_MIC) == 0) return;

    const size_t participant = rxBackendParticipant(serial);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) { client_.sendMicLedEndpoint(to, ctrlIdx, state); }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

bool BackendFeedbackRouter::publishReducedHapticRumble(uint32_t serial, uint32_t gen,
                                                       const RumbleReport& level) {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    const uint32_t packedLevel = packMotors(level);
    const size_t participant = rxAudioParticipant(serial, 1);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(hot_, serial, gen, to, ctrlIdx);
        bool counted = false;
        if (read == EndpointRead::Bound) {
            RumbleHotState& st = rumbleHot_[serial];
            if (st.gen.load(std::memory_order_acquire) == gen) {
                counted = true;
                const uint32_t nowMs = hotMs(std::chrono::steady_clock::now());
                const uint32_t expMs = static_cast<uint32_t>(std::min<uint64_t>(
                    uint64_t{nowMs} + satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS,
                    uint64_t{RUMBLE_EXP_MAX_FINITE}));
                st.hapticPacked.store(packTimedMotors(packedLevel, expMs),
                                      std::memory_order_release);
                (void)drainRumbleTx(
                    st, gen, /*fromHid=*/false, satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS,
                    /*force=*/false,
                    [&](const RumbleReport& stamped, std::chrono::steady_clock::time_point) {
                        client_.sendRumbleEndpoint(to, ctrlIdx, stamped);
                    });
            }
        }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return counted;
        std::this_thread::yield();
    }
    return false;
}

bool BackendFeedbackRouter::forwardRumbleLocked(Connection& conn, Controller& ctrl,
                                                uint16_t wireDurationMs, bool force) {
    const bool validSerial =
        ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS);
    RumbleHotState* hotSt = validSerial ? &rumbleHot_[ctrl.serialNo] : nullptr;
    const bool hotMatches =
        hotSt != nullptr && hotSt->gen.load(std::memory_order_acquire) == ctrl.plugGen;

    if (hotMatches) {
        hotSt->hidLevel.store(packMotors(ctrl.hidRumble), std::memory_order_release);
        return drainRumbleTx(
            *hotSt, ctrl.plugGen, /*fromHid=*/true, wireDurationMs, force,
            [&](const RumbleReport& stamped, std::chrono::steady_clock::time_point now) {
                ctrl.lastRumble = stamped;
                ctrl.lastRumbleValid = true;
                ctrl.lastRumbleSentAt = now;
                ctrl.lastRumbleExpiresAt =
                    stamped.durationMs == 0 ? std::chrono::steady_clock::time_point::max()
                                            : now + std::chrono::milliseconds(stamped.durationMs);
                client_.sendRumble(conn, ctrl.index, stamped);
            });
    }

    const auto now = std::chrono::steady_clock::now();
    uint16_t hapticStrong = 0;
    uint16_t hapticWeak = 0;
    if (now < ctrl.hapticRumbleExpiresAt) {
        hapticStrong = ctrl.hapticRumble.strongMagnitude;
        hapticWeak = ctrl.hapticRumble.weakMagnitude;
    }

    RumbleReport mixed;
    mixed.strongMagnitude = std::max(ctrl.hidRumble.strongMagnitude, hapticStrong);
    mixed.weakMagnitude = std::max(ctrl.hidRumble.weakMagnitude, hapticWeak);
    const uint32_t mixedPacked = packMotors(mixed);

    const bool lastValid = ctrl.lastRumbleValid;
    const bool lastExpired = lastValid && now >= ctrl.lastRumbleExpiresAt;
    const uint32_t lastPacked = packMotors(ctrl.lastRumble);
    if (!force && lastValid && !lastExpired && lastPacked == mixedPacked) { return false; }

    RumbleReport stamped = mixed;
    stamped.durationMs = wireDurationMs;
    ctrl.lastRumble = stamped;
    ctrl.lastRumbleValid = true;
    ctrl.lastRumbleSentAt = now;
    ctrl.lastRumbleExpiresAt = wireDurationMs == 0
                                   ? std::chrono::steady_clock::time_point::max()
                                   : now + std::chrono::milliseconds(wireDurationMs);
    client_.sendRumble(conn, ctrl.index, stamped);
    return true;
}

void BackendFeedbackRouter::seedRumbleLocked(Controller& ctrl) {
    const uint32_t motors = hidMotors_[ctrl.serialNo].load(std::memory_order_acquire);
    ctrl.hidRumble.strongMagnitude = static_cast<uint16_t>(motors);
    ctrl.hidRumble.weakMagnitude = static_cast<uint16_t>(motors >> 16U);
    if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        RumbleHotState& st = rumbleHot_[ctrl.serialNo];
        if (st.gen.load(std::memory_order_acquire) == ctrl.plugGen) {
            st.hidLevel.store(motors, std::memory_order_release);
        }
    }
}

void BackendFeedbackRouter::sendSeededRumbleLocked(Connection& conn) {
    for (Controller& ctrl : conn.controllers) {
        const bool held = ctrl.hidRumble.strongMagnitude != 0 || ctrl.hidRumble.weakMagnitude != 0;
        if (ctrl.active && held && !ctrl.lastRumbleValid) {
            forwardRumbleLocked(conn, ctrl, RUMBLE_WIRE_DURATION_MS, false);
        }
    }
}

void BackendFeedbackRouter::resendFeedbackStateLocked(const Connection& conn) {
    for (const auto& ctrl : conn.controllers) {
        if (ctrl.active) resendControllerFeedbackStateLocked(conn, ctrl);
    }
}

void BackendFeedbackRouter::resendControllerFeedbackStateLocked(const Connection& conn,
                                                                const Controller& ctrl) {
    const bool hasHot =
        ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
        feedbackHot_[ctrl.serialNo].gen.load(std::memory_order_acquire) == ctrl.plugGen;
    if (hasHot) {
        const FeedbackHotState& fb = feedbackHot_[ctrl.serialNo];
        const uint32_t lb = fb.lightbarPacked.load(std::memory_order_acquire);
        if ((lb & 0x01000000U) != 0U && ctrl.lightbarCapable()) {
            client_.sendLightbar(conn, ctrl.index, static_cast<uint8_t>(lb >> 16U),
                                 static_cast<uint8_t>(lb >> 8U), static_cast<uint8_t>(lb));
        }
        TriggerEffectsReport trig{};
        bool trigValid = false;
        if (fb.readTriggers(trig, trigValid) && trigValid && ctrl.triggerEffectsCapable()) {
            client_.sendTriggerEffects(conn, ctrl.index, trig);
        }
        const uint16_t pl = fb.playerLedsPacked.load(std::memory_order_acquire);
        if ((pl & 0x0100U) != 0U && ctrl.playerLedsCapable()) {
            client_.sendPlayerLeds(conn, ctrl.index, static_cast<uint8_t>(pl));
        }
        return;
    }
    if (ctrl.lastLightbarValid && ctrl.lightbarCapable()) {
        client_.sendLightbar(conn, ctrl.index, ctrl.lightbarR, ctrl.lightbarG, ctrl.lightbarB);
    }
    if (ctrl.lastTriggerEffectsValid && ctrl.triggerEffectsCapable()) {
        client_.sendTriggerEffects(conn, ctrl.index, ctrl.lastTriggerEffects);
    }
    if (ctrl.lastPlayerLedsValid && ctrl.playerLedsCapable()) {
        client_.sendPlayerLeds(conn, ctrl.index, ctrl.playerLeds);
    }
}

int BackendFeedbackRouter::refreshRumbleLocked(
    std::unordered_map<uint32_t, Connection>& connections) {
    const auto now = std::chrono::steady_clock::now();
    int sent = 0;
    for (auto& [token, conn] : connections) {
        (void)token;
        std::atomic<bool>& pending = conn.hot->feedbackPending;
        if (pending.load(std::memory_order_acquire) &&
            pending.exchange(false, std::memory_order_acq_rel)) {
            resendFeedbackStateLocked(conn);
        }
        for (auto& ctrl : conn.controllers) {
            if (!ctrl.active || ctrl.serialNo == 0) continue;
            if (ctrl.testHeldLanes != 0 && now >= ctrl.testHoldEndsAt) {
                giveBackTestHoldLocked(conn, ctrl);
            }
            RumbleHotState& hotSt = rumbleHot_[ctrl.serialNo];
            const bool hotMatches = hotSt.gen.load(std::memory_order_acquire) == ctrl.plugGen;
            const uint32_t hidMotors = hotMatches ? hotSt.hidLevel.load(std::memory_order_acquire)
                                                  : packMotors(ctrl.hidRumble);
            const uint32_t nowMs = hotMs(now);
            if (hidMotors != 0U) {
                ctrl.hidRumble.strongMagnitude = static_cast<uint16_t>(hidMotors);
                ctrl.hidRumble.weakMagnitude = static_cast<uint16_t>(hidMotors >> 16U);
                const uint32_t lastMs =
                    hotMatches ? hotSt.lastSentMs.load(std::memory_order_acquire) : 0U;
                const bool refreshDue =
                    (hotMatches && lastMs != 0U)
                        ? (nowMs >= lastMs &&
                           (nowMs - lastMs) >= static_cast<uint32_t>(RUMBLE_REFRESH_MS))
                        : (now - ctrl.lastRumbleSentAt >=
                           std::chrono::milliseconds(RUMBLE_REFRESH_MS));
                if (refreshDue &&
                    forwardRumbleLocked(conn, ctrl, RUMBLE_WIRE_DURATION_MS, /*force=*/true)) {
                    sent++;
                }
                continue;
            }
            uint64_t hapPacked =
                hotMatches ? hotSt.hapticPacked.load(std::memory_order_acquire) : 0ULL;
            const auto hapExp = static_cast<uint32_t>(hapPacked >> 32U);
            const bool hapticStale = hotMatches ? (hapExp == 0U || nowMs >= hapExp)
                                                : (now >= ctrl.hapticRumbleExpiresAt);
            const uint64_t lastPacked =
                hotMatches ? hotSt.lastSentPacked.load(std::memory_order_acquire) : 0ULL;
            const bool cacheNonZero =
                hotMatches ? (static_cast<uint32_t>(lastPacked >> 32U) != 0U &&
                              static_cast<uint32_t>(lastPacked) != 0U)
                           : (ctrl.lastRumbleValid && (ctrl.lastRumble.strongMagnitude != 0 ||
                                                       ctrl.lastRumble.weakMagnitude != 0));
            if (hapticStale && cacheNonZero) {
                ctrl.hapticRumble = RumbleReport{};
                if (hotMatches && hapPacked != 0ULL) {
                    (void)hotSt.hapticPacked.compare_exchange_strong(
                        hapPacked, 0ULL, std::memory_order_acq_rel, std::memory_order_acquire);
                }
                if (forwardRumbleLocked(conn, ctrl,
                                        satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS,
                                        /*force=*/false)) {
                    sent++;
                }
            }
        }
    }
    return sent;
}

void BackendFeedbackRouter::sendTestLaneLocked(const Connection& conn, const Controller& ctrl,
                                               satellite::FeedbackLane lane) {
    using satellite::FeedbackLane;
    switch (lane) {
    case FeedbackLane::Rumble:
        client_.sendRumble(conn, ctrl.index, satellite::testRumbleReport());
        return;
    case FeedbackLane::Lightbar:
        client_.sendLightbar(conn, ctrl.index, satellite::TEST_LIGHTBAR_LEVEL,
                             satellite::TEST_LIGHTBAR_LEVEL, satellite::TEST_LIGHTBAR_LEVEL);
        return;
    case FeedbackLane::PlayerLeds:
        client_.sendPlayerLeds(conn, ctrl.index, satellite::TEST_PLAYER_LEDS_MASK);
        return;
    case FeedbackLane::TriggerEffects:
        client_.sendTriggerEffects(conn, ctrl.index, satellite::testTriggerEffectsReport());
        return;
    }
}

void BackendFeedbackRouter::giveBackTestLaneLocked(const Connection& conn, const Controller& ctrl,
                                                   satellite::FeedbackLane lane) {
    using satellite::FeedbackLane;
    const bool hasHot =
        ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
        feedbackHot_[ctrl.serialNo].gen.load(std::memory_order_acquire) == ctrl.plugGen;
    switch (lane) {
    case FeedbackLane::Rumble:
        return;
    case FeedbackLane::Lightbar: {
        bool set = ctrl.lastLightbarValid;
        uint8_t r = set ? ctrl.lightbarR : 0;
        uint8_t g = set ? ctrl.lightbarG : 0;
        uint8_t b = set ? ctrl.lightbarB : 0;
        if (hasHot) {
            const uint32_t lb =
                feedbackHot_[ctrl.serialNo].lightbarPacked.load(std::memory_order_acquire);
            set = (lb & 0x01000000U) != 0U;
            r = set ? static_cast<uint8_t>(lb >> 16U) : 0;
            g = set ? static_cast<uint8_t>(lb >> 8U) : 0;
            b = set ? static_cast<uint8_t>(lb) : 0;
        }
        client_.sendLightbar(conn, ctrl.index, r, g, b);
        return;
    }
    case FeedbackLane::PlayerLeds: {
        uint8_t mask = ctrl.lastPlayerLedsValid ? ctrl.playerLeds : 0;
        if (hasHot) {
            const uint16_t pl =
                feedbackHot_[ctrl.serialNo].playerLedsPacked.load(std::memory_order_acquire);
            mask = (pl & 0x0100U) != 0U ? static_cast<uint8_t>(pl) : 0;
        }
        client_.sendPlayerLeds(conn, ctrl.index, mask);
        return;
    }
    case FeedbackLane::TriggerEffects: {
        TriggerEffectsReport report =
            ctrl.lastTriggerEffectsValid ? ctrl.lastTriggerEffects : TriggerEffectsReport{};
        if (hasHot) {
            TriggerEffectsReport hotTr{};
            bool valid = false;
            if (feedbackHot_[ctrl.serialNo].readTriggers(hotTr, valid)) {
                report = valid ? hotTr : TriggerEffectsReport{};
            }
        }
        client_.sendTriggerEffects(conn, ctrl.index, report);
        return;
    }
    }
}

void BackendFeedbackRouter::giveBackTestHoldLocked(const Connection& conn, Controller& ctrl) {
    for (const satellite::FeedbackLaneInfo& info : satellite::FEEDBACK_LANES) {
        if (testHolds(ctrl, info.lane)) giveBackTestLaneLocked(conn, ctrl, info.lane);
    }
    ctrl.testHeldLanes = 0;
    if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
        feedbackHot_[ctrl.serialNo].gen.load(std::memory_order_acquire) == ctrl.plugGen) {
        feedbackHot_[ctrl.serialNo].testHeldLanes.store(0, std::memory_order_release);
    }
}

void BackendFeedbackRouter::applyTestHoldLocked(Controller& ctrl, uint8_t heldMask,
                                                std::chrono::steady_clock::time_point endsAt) {
    ctrl.testHeldLanes |= heldMask;
    ctrl.testHoldEndsAt = endsAt;
    if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
        feedbackHot_[ctrl.serialNo].gen.load(std::memory_order_acquire) == ctrl.plugGen) {
        feedbackHot_[ctrl.serialNo].testHeldLanes.store(ctrl.testHeldLanes,
                                                        std::memory_order_release);
    }
}

void BackendFeedbackRouter::populateSnapshotFeedback(const Controller& ctrl,
                                                     FeedbackSnapshotFields& fields) const {
    if (ctrl.serialNo < 1 || ctrl.serialNo > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    const FeedbackHotState& fb = feedbackHot_[ctrl.serialNo];
    if (fb.gen.load(std::memory_order_acquire) != ctrl.plugGen) return;

    const uint32_t lb = fb.lightbarPacked.load(std::memory_order_acquire);
    if ((lb & 0x01000000U) != 0U) {
        fields.lightbarKnown = true;
        fields.lightbarR = static_cast<uint8_t>(lb >> 16U);
        fields.lightbarG = static_cast<uint8_t>(lb >> 8U);
        fields.lightbarB = static_cast<uint8_t>(lb);
        fields.output.lightbarR = fields.lightbarR;
        fields.output.lightbarG = fields.lightbarG;
        fields.output.lightbarB = fields.lightbarB;
    }
    if (const uint64_t rCnt = fb.rumbleCount.load(std::memory_order_relaxed); rCnt > 0) {
        const uint32_t rm = fb.rumbleMotors.load(std::memory_order_relaxed);
        fields.output.rumble.count = rCnt;
        fields.output.rumble.atMs = fb.rumbleAtMs.load(std::memory_order_relaxed);
        fields.output.rumbleStrong = static_cast<uint16_t>(rm);
        fields.output.rumbleWeak = static_cast<uint16_t>(rm >> 16U);
    }
    if (const uint64_t lbCnt = fb.lightbarCount.load(std::memory_order_relaxed); lbCnt > 0) {
        fields.output.lightbar.count = lbCnt;
        fields.output.lightbar.atMs = fb.lightbarAtMs.load(std::memory_order_relaxed);
    }
    if (const uint64_t trCnt = fb.triggerCount.load(std::memory_order_relaxed); trCnt > 0) {
        fields.output.triggerEffects.count = trCnt;
        fields.output.triggerEffects.atMs = fb.triggerAtMs.load(std::memory_order_relaxed);
        TriggerEffectsReport tr{};
        bool trValid = false;
        if (fb.readTriggers(tr, trValid) && trValid) fields.output.triggers = tr;
    }
    if (const uint64_t plCnt = fb.playerLedsCount.load(std::memory_order_relaxed); plCnt > 0) {
        fields.output.playerLeds.count = plCnt;
        fields.output.playerLeds.atMs = fb.playerLedsAtMs.load(std::memory_order_relaxed);
        fields.output.playerLedsMask =
            static_cast<uint8_t>(fb.playerLedsPacked.load(std::memory_order_relaxed));
    }
    if (const uint64_t mlCnt = fb.micLedCount.load(std::memory_order_relaxed); mlCnt > 0) {
        fields.output.micLed.count = mlCnt;
        fields.output.micLed.atMs = fb.micLedAtMs.load(std::memory_order_relaxed);
        fields.output.micLedState =
            static_cast<uint8_t>(fb.micLedPacked.load(std::memory_order_relaxed));
    }
    if (const int64_t lastAt = fb.lastGameOutputAtMs.load(std::memory_order_acquire); lastAt > 0) {
        fields.lastGameOutput =
            static_cast<GameOutputKind>(fb.lastGameOutput.load(std::memory_order_relaxed));
        fields.lastGameOutputAtMs = lastAt;
    }
}

} // namespace satellite::session
