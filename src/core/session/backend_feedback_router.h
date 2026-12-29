// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-free backend feedback & rumble/haptic mixing router for SessionService.
// Hot backend callbacks (rumble, lightbar, trigger effects, player LEDs, mic LED,
// haptic-to-rumble reduction) run 100% lock-free using exact 64-byte RumbleHotState
// and seqlock FeedbackHotState; cold TX/refresh/test methods run under caller-held
// `service.state`. Zero internal locks.
#pragma once

#include "core/audio/haptic_envelope.h"
#include "core/feedback_test.h"
#include "core/hot_table.h"
#include "core/ports.h"
#include "core/session/hot_endpoint.h"
#include "core/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <unordered_map>

namespace satellite::session {

struct ExternalGamepadFeedback {
    void* user = nullptr;
    void (*onRumble)(void* user, uint32_t serial,
                     const RumbleReport& report) noexcept = nullptr;
    void (*onLightbar)(void* user, uint32_t serial, uint8_t r, uint8_t g,
                       uint8_t b) noexcept = nullptr;
    void (*onTriggerEffects)(void* user, uint32_t serial,
                             const TriggerEffectsReport& report) noexcept = nullptr;
    void (*onPlayerLeds)(void* user, uint32_t serial, uint8_t ledMask) noexcept = nullptr;
};

struct alignas(64) RumbleHotState {
    std::atomic<uint32_t> gen{0};
    std::atomic<uint32_t> hidLevel{0};
    std::atomic<uint64_t> hapticPacked{0};
    std::atomic<uint64_t> lastSentPacked{0};
    std::atomic<uint32_t> hapticSentMs{0};
    std::atomic<uint32_t> lastSentMs{0};
    std::atomic<uint32_t> txState{0};
    std::array<uint8_t, 64U - (5U * sizeof(std::atomic<uint32_t>)) -
                            (2U * sizeof(std::atomic<uint64_t>))>
        pad_{};
};
static_assert(sizeof(RumbleHotState) == 64U);

struct FeedbackHotState {
    std::atomic<uint32_t> gen{0};
    std::atomic<uint8_t> testHeldLanes{0};
    std::atomic<uint8_t> lastGameOutput{0};
    std::atomic<uint16_t> playerLedsPacked{0};
    std::atomic<uint16_t> micLedPacked{0};
    std::atomic<uint32_t> lightbarPacked{0};
    std::atomic<uint32_t> rumbleMotors{0};
    std::atomic<uint64_t> rumbleCount{0};
    std::atomic<int64_t> rumbleAtMs{0};
    std::atomic<uint64_t> lightbarCount{0};
    std::atomic<int64_t> lightbarAtMs{0};
    std::atomic<uint64_t> triggerCount{0};
    std::atomic<int64_t> triggerAtMs{0};
    std::atomic<uint64_t> playerLedsCount{0};
    std::atomic<int64_t> playerLedsAtMs{0};
    std::atomic<uint64_t> micLedCount{0};
    std::atomic<int64_t> micLedAtMs{0};
    std::atomic<int64_t> lastGameOutputAtMs{0};
    std::atomic<uint32_t> triggerSeq{0};
    bool triggerValid = false;
    TriggerEffectsReport triggers{};

    void reset(uint32_t newGen) noexcept;
    bool updateTriggers(const TriggerEffectsReport& report) noexcept;
    bool readTriggers(TriggerEffectsReport& out, bool& outValid) const noexcept;
};

struct FeedbackSnapshotFields {
    bool lightbarKnown = false;
    uint8_t lightbarR = 0;
    uint8_t lightbarG = 0;
    uint8_t lightbarB = 0;
    GameOutputKind lastGameOutput = GameOutputKind::None;
    int64_t lastGameOutputAtMs = 0;
    GameOutputRecord output{};
};

class BackendFeedbackRouter {
  public:
    BackendFeedbackRouter(HotTable& hot, RxEpoch& rx, IClientPort& client,
                          std::chrono::steady_clock::time_point startedAt) noexcept
        : hot_(hot), rx_(rx), client_(client), startedAt_(startedAt) {}

    // ---- Serial / plug-generation hot state resets ----
    void clearHidMotors(uint32_t serial) noexcept;
    void resetHotForSerial(uint32_t serial, uint32_t plugGen) noexcept;

    // ---- External GameStream feedback registration ----
    void installExternalFeedback(uint32_t serial, const ExternalGamepadFeedback* fb) noexcept;
    void detachExternalFeedback(uint32_t serial) noexcept;

    // ---- Lock-free hot backend callbacks ----
    void handleRumbleFromBackend(uint32_t serial, const RumbleReport& report,
                                 uint16_t wireDurationMs = RUMBLE_WIRE_DURATION_MS);
    void handleLightbarFromBackend(uint32_t serial, uint8_t r, uint8_t g, uint8_t b);
    void handleTriggerEffectsFromBackend(uint32_t serial, const TriggerEffectsReport& report);
    void handlePlayerLedsFromBackend(uint32_t serial, uint8_t ledMask);
    void handleMicLedFromBackend(uint32_t serial, uint8_t state);

    // Invoked lock-free on AudioWorker from OutboundAudioRouter::reduceHapticWindow().
    // Returns true if a bound slot matched `gen` (so caller bumps hapticReducedToRumble).
    bool publishReducedHapticRumble(uint32_t serial, uint32_t gen, const RumbleReport& level);

    // ---- Caller-locked (`service.state`) rumble, replay, refresh, test & snapshot ----
    bool forwardRumbleLocked(Connection& conn, Controller& ctrl, uint16_t wireDurationMs,
                             bool force);
    void seedRumbleLocked(Controller& ctrl);
    void sendSeededRumbleLocked(Connection& conn);
    void resendFeedbackStateLocked(const Connection& conn);
    void resendControllerFeedbackStateLocked(const Connection& conn, const Controller& ctrl);
    int refreshRumbleLocked(std::unordered_map<uint32_t, Connection>& connections);

    void sendTestLaneLocked(const Connection& conn, const Controller& ctrl,
                            satellite::FeedbackLane lane);
    void giveBackTestLaneLocked(const Connection& conn, const Controller& ctrl,
                                satellite::FeedbackLane lane);
    void giveBackTestHoldLocked(const Connection& conn, Controller& ctrl);
    void applyTestHoldLocked(Controller& ctrl, uint8_t heldMask,
                             std::chrono::steady_clock::time_point endsAt);

    void populateSnapshotFeedback(const Controller& ctrl, FeedbackSnapshotFields& fields) const;

  private:
    static constexpr uint32_t RUMBLE_EXP_INFINITE = 0xFFFFFFFFU;
    static constexpr uint32_t RUMBLE_EXP_MAX_FINITE = 0xFFFFFFFEU;
    static constexpr uint32_t RUMBLE_TX_EMITTING = 1U << 0U;
    static constexpr uint32_t RUMBLE_TX_DIRTY = 1U << 1U;
    static constexpr uint32_t RUMBLE_TX_FORCE = 1U << 2U;
    static constexpr uint32_t RUMBLE_TX_FROM_HID = 1U << 3U;
    static constexpr uint32_t RUMBLE_TX_DUR_SHIFT = 16U;

    static uint64_t packTimedMotors(uint32_t motors, uint32_t expiresMs) noexcept {
        return (static_cast<uint64_t>(expiresMs) << 32U) | static_cast<uint64_t>(motors);
    }

    uint32_t hotMs(std::chrono::steady_clock::time_point now) const noexcept;

    template <typename EmitFn>
    bool drainRumbleTx(RumbleHotState& st, uint32_t gen, bool fromHid,
                       uint16_t requestedDurationMs, bool force, EmitFn&& emit);

    HotTable& hot_;
    RxEpoch& rx_;
    IClientPort& client_;
    std::chrono::steady_clock::time_point startedAt_;

    std::array<std::atomic<uint32_t>, MAX_BACKEND_CONTROLLERS + 1> hidMotors_{};
    std::array<FeedbackHotState, MAX_BACKEND_CONTROLLERS + 1> feedbackHot_{};
    std::array<RumbleHotState, MAX_BACKEND_CONTROLLERS + 1> rumbleHot_{};
    std::array<std::atomic<const ExternalGamepadFeedback*>, MAX_BACKEND_CONTROLLERS + 1>
        externalFeedback_{};
    std::array<std::atomic<uint32_t>, MAX_BACKEND_CONTROLLERS + 1> externalFeedbackInFlight_{};
};

} // namespace satellite::session
