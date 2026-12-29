// SPDX-License-Identifier: LGPL-3.0-or-later

#include "session_service.h"

#include "core/audio/haptic_envelope.h"
#include "core/hex.h"
#include "ipv4_util.h"

#include <algorithm>
#include <cstring>

// std::random not libsodium, to keep the core libsodium-free. These values need
// uniqueness, not secrecy: session security rests on the pairing key feeding the
// injected KeyDeriver.
#include <random>

using satellite::formatIPv4Nbo;
using satellite::parseIPv4Nbo;

static constexpr const char* CONNECTION_ID_PREFIX = "conn_";

static uint32_t makeRandomToken() {
    static std::random_device rd;
    static std::mt19937 gen(rd());
    std::uniform_int_distribution<uint32_t> dist(1, UINT32_MAX);
    return dist(gen);
}

namespace {

uint32_t padInfoWord(const Controller& ctrl) {
    return ctrl.active ? hotPadInfo(ctrl.caps, ctrl.controllerType, ctrl.touchpadMode) : 0u;
}

uint32_t padGenWord(const Controller& ctrl) { return ctrl.active ? ctrl.plugGen : 0u; }

uint32_t padStampWord(const Controller& ctrl) { return ctrl.active ? ctrl.pointerStamp : 0u; }

uint32_t sessionWord(const Connection& conn) {
    return hotSessionWord(conn.epoch, conn.mouseControlGranted,
                          conn.protocolVersion >= PROTOCOL_VERSION_POINTER_V5, conn.screen.granted,
                          conn.keyboardControlGranted, conn.clipboardGranted, conn.inputInteractive,
                          conn.inputGamepad);
}

uint32_t packMotors(const RumbleReport& report) {
    return static_cast<uint32_t>(report.strongMagnitude) |
           (static_cast<uint32_t>(report.weakMagnitude) << 16U);
}

constexpr uint32_t RUMBLE_EXP_INFINITE = 0xFFFFFFFFU;
constexpr uint32_t RUMBLE_EXP_MAX_FINITE = 0xFFFFFFFEU;
constexpr uint32_t RUMBLE_TX_EMITTING = 1U << 0U;
constexpr uint32_t RUMBLE_TX_DIRTY = 1U << 1U;
constexpr uint32_t RUMBLE_TX_FORCE = 1U << 2U;
constexpr uint32_t RUMBLE_TX_FROM_HID = 1U << 3U;
constexpr uint32_t RUMBLE_TX_DUR_SHIFT = 16U;

uint64_t packTimedMotors(uint32_t motors, uint32_t expiresMs) noexcept {
    return (static_cast<uint64_t>(expiresMs) << 32U) | static_cast<uint64_t>(motors);
}

uint8_t packAudioPolicy(ControllerAudioPolicy policy) noexcept {
    uint8_t bits = 0U;
    if (policy.mic) bits |= 0x01U;
    if (policy.speaker) bits |= 0x02U;
    if (policy.haptics) bits |= 0x04U;
    return bits;
}

ControllerAudioPolicy unpackAudioPolicy(uint8_t bits) noexcept {
    return ControllerAudioPolicy{(bits & 0x01U) != 0U, (bits & 0x02U) != 0U, (bits & 0x04U) != 0U};
}

void publishControllers(const Connection& conn, HotTable& table) {
    for (uint32_t serial = 1; serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS); serial++) {
        const uint32_t owner = table.padOwners[serial].load(std::memory_order_relaxed);
        if (owner == 0 || hotOwnerSlot(owner) != conn.slot) continue;
        const Controller& ctrl = conn.controllers[hotOwnerIndex(owner)];
        if (!ctrl.active || ctrl.serialNo != serial) {
            table.padOwners[serial].store(0, std::memory_order_release);
        }
    }
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        const Controller& ctrl = conn.controllers[i];
        if (!ctrl.active || ctrl.serialNo == 0 ||
            ctrl.serialNo > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
            continue;
        }
        table.padOwners[ctrl.serialNo].store(hotPadOwner(conn.slot, static_cast<uint8_t>(i)),
                                             std::memory_order_release);
    }
    HotSlot& hot = *conn.hot;
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        const Controller& ctrl = conn.controllers[i];
        hot.ctrl[i].store(hotCtrlWord(ctrl.active, ctrl.serialNo), std::memory_order_relaxed);
        hot.padInfo[i].store(padInfoWord(ctrl), std::memory_order_relaxed);
        hot.padGen[i].store(padGenWord(ctrl), std::memory_order_relaxed);
        hot.padStamp[i].store(padStampWord(ctrl), std::memory_order_relaxed);
    }
    hot.session.store(sessionWord(conn), std::memory_order_relaxed);
}

bool controllersPublished(const Connection& conn) {
    const HotSlot& hot = *conn.hot;
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        const Controller& ctrl = conn.controllers[i];
        const uint32_t word = hotCtrlWord(ctrl.active, ctrl.serialNo);
        if (hot.ctrl[i].load(std::memory_order_relaxed) != word) return false;
        if (hot.padInfo[i].load(std::memory_order_relaxed) != padInfoWord(ctrl)) return false;
        if (hot.padGen[i].load(std::memory_order_relaxed) != padGenWord(ctrl)) return false;
        if (hot.padStamp[i].load(std::memory_order_relaxed) != padStampWord(ctrl)) return false;
    }
    return hot.session.load(std::memory_order_relaxed) == sessionWord(conn);
}

uint8_t safeTouchpadMode(uint8_t mode) {
    return mode < TOUCHPAD_MODE_COUNT ? mode : TOUCHPAD_MODE_OFF;
}

class ConnectionWrite {
  public:
    ConnectionWrite(Connection& conn, const RxEpoch& rx, HotTable& table)
        : conn_(conn), table_(table), write_(*conn.hot, rx) {}
    ~ConnectionWrite() { close(); }
    ConnectionWrite(const ConnectionWrite&) = delete;
    ConnectionWrite& operator=(const ConnectionWrite&) = delete;

    void close() {
        if (!open_) return;
        open_ = false;
        publishControllers(conn_, table_);
        write_.close();
    }

  private:
    Connection& conn_;
    HotTable& table_;
    HotWrite write_;
    bool open_ = true;
};

void recordDatagram(HotSlot& slot, uint32_t keyEpoch, uint32_t counter, uint64_t clientAddr,
                    std::chrono::steady_clock::time_point now) {
    if (slot.clientAddr.load(std::memory_order_relaxed) != clientAddr) {
        slot.clientAddr.store(clientAddr, std::memory_order_release);
    }
    slot.lastCounter.store(counter, std::memory_order_relaxed);
    const auto ts = now.time_since_epoch().count() != 0 ? now : std::chrono::steady_clock::now();
    slot.lastPacketTicks.store(hotTicks(ts), std::memory_order_relaxed);
    if (slot.replayKeyEpoch.load(std::memory_order_relaxed) == keyEpoch) return;
    slot.replayKeyEpoch.store(keyEpoch, std::memory_order_release);
    slot.feedbackPending.store(true, std::memory_order_release);
}

std::chrono::steady_clock::time_point lastPacketAt(const Connection& conn) {
    return hotTime(conn.hot->lastPacketTicks.load(std::memory_order_acquire));
}

constexpr int RX_READ_ATTEMPTS = 64;
constexpr int AUDIO_READ_ATTEMPTS = 64;

void publishRxMotion(RxPad& rx, const MotionReport& report, bool delivered) {
    rx.ownFlags |= RX_PAD_MOTION;
    rx.ownFlags =
        delivered ? (rx.ownFlags | RX_PAD_MOTION_SINK) : (rx.ownFlags & ~RX_PAD_MOTION_SINK);
    rx.beginWrite();
    storeWords(rx.motion, report);
    rx.flags.store(rx.ownFlags, std::memory_order_relaxed);
    rx.endWrite();
}

void publishRxBattery(RxPad& rx, const BatteryReport& report) {
    rx.ownFlags |= RX_PAD_BATTERY;
    rx.beginWrite();
    rx.battery.store(static_cast<uint32_t>(report.level) |
                         (static_cast<uint32_t>(report.status) << 8U),
                     std::memory_order_relaxed);
    rx.flags.store(rx.ownFlags, std::memory_order_relaxed);
    rx.endWrite();
}

void publishRxTouchpad(RxPad& rx, const TouchpadReport& report, uint8_t mode, uint32_t keyEpoch) {
    rx.ownFlags |= RX_PAD_TOUCHPAD;
    rx.beginWrite();
    storeWords(rx.touchpad, report);
    rx.touchpadMode.store(mode, std::memory_order_relaxed);
    rx.touchpadKeyEpoch.store(keyEpoch, std::memory_order_relaxed);
    rx.flags.store(rx.ownFlags, std::memory_order_relaxed);
    rx.endWrite();
}

int64_t wallClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool readRxPad(const RxPad& rx, RxPadView& out) {
    for (int attempt = 0; attempt < RX_READ_ATTEMPTS; attempt++) {
        if (rx.read(out)) return true;
        std::this_thread::yield();
    }
    return false;
}

} // namespace

SessionService::SessionService(IGamepadPort& backend, IClientPort& client, ILogPort& log,
                               KeyDeriver keyDeriver, IAudioCodecFactory* audioCodecs,
                               ProcessBarrierFn processBarrier)
    : backend_(backend), client_(client), log_(log), keyDeriver_(std::move(keyDeriver)),
      audioCodecs_(audioCodecs), rx_(processBarrier) {
    // The `this`-capturing lambdas are safe: SessionService outlives the adapter,
    // and the adapter joins its notification workers before the callbacks fire.
    backend_.setRumbleCallback(
        [this](uint32_t serial, const RumbleReport& r) { handleRumbleFromBackend(serial, r); });
    backend_.setLightbarCallback([this](uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
        handleLightbarFromBackend(serial, r, g, b);
    });
    backend_.setTriggerEffectsCallback([this](uint32_t serial, const TriggerEffectsReport& r) {
        handleTriggerEffectsFromBackend(serial, r);
    });
    backend_.setPlayerLedsCallback(
        [this](uint32_t serial, uint8_t ledMask) { handlePlayerLedsFromBackend(serial, ledMask); });
    // The two audio handlers report whether a frame went out, which the tests
    // pin; the sinks have nobody to tell. Every reason for a false is either a
    // gate that is meant to be silent (policy off, no capable sender, a stray
    // serial) or already counted in the audio stats (contention, encode).
    backend_.setSpeakerAudioCallback([this](uint32_t serial, const int16_t* pcm, size_t frames) {
        handleSpeakerAudioFromBackend(serial, pcm, frames);
    });
    backend_.setHapticAudioCallback([this](uint32_t serial, const int16_t* pcm, size_t frames) {
        handleHapticAudioFromBackend(serial, pcm, frames);
    });
    backend_.setMicLedCallback(
        [this](uint32_t serial, uint8_t state) { handleMicLedFromBackend(serial, state); });
}

SessionService::~SessionService() {
    for (uint32_t serial = 1; serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS); ++serial) {
        clearStagedAudioCodecsForSerial(serial);
    }
}

void SessionService::setAudioPolicy(AudioPolicyFn fn) noexcept {
    audioPolicySource_.store(fn, std::memory_order_release);
    notifyAudioPolicyChanged();
}

void SessionService::setAudioPolicy(ControllerAudioPolicy policy) noexcept {
    audioPolicySource_.store(nullptr, std::memory_order_release);
    audioPolicyBits_.store(packAudioPolicy(policy), std::memory_order_release);
}

void SessionService::notifyAudioPolicyChanged() noexcept {
    const AudioPolicyFn fn = audioPolicySource_.load(std::memory_order_acquire);
    if (fn != nullptr) { audioPolicyBits_.store(packAudioPolicy(fn()), std::memory_order_release); }
}

void SessionService::setMousePolicy(MousePolicyFn fn) {
    mousePolicy_.store(fn, std::memory_order_release);
    notifyMousePolicyChanged();
}

void SessionService::setAllowMouseControl(bool allow) {
    allowMouseControl_.store(allow, std::memory_order_release);
    notifyMousePolicyChanged();
}

void SessionService::setKeyboardPolicy(BoolPolicyFn fn) noexcept {
    keyboardPolicy_.store(fn, std::memory_order_release);
}

void SessionService::setAllowKeyboardControl(bool allow) noexcept {
    allowKeyboardControl_.store(allow, std::memory_order_release);
    if (!allow) {
        PointerCommand cmd;
        cmd.kind = PointerCommand::Kind::ReleaseAllKeys;
        pointer_.post(cmd);
    }
}

bool SessionService::isKeyboardControlAllowed() const noexcept {
    const BoolPolicyFn fn = keyboardPolicy_.load(std::memory_order_acquire);
    return fn != nullptr ? fn() : allowKeyboardControl_.load(std::memory_order_acquire);
}

void SessionService::setClipboardPolicy(BoolPolicyFn fn) noexcept {
    clipboardPolicy_.store(fn, std::memory_order_release);
}

void SessionService::setAllowClipboardSync(bool allow) noexcept {
    allowClipboardSync_.store(allow, std::memory_order_release);
}

bool SessionService::isClipboardSyncAllowed() const noexcept {
    const BoolPolicyFn fn = clipboardPolicy_.load(std::memory_order_acquire);
    return fn != nullptr ? fn() : allowClipboardSync_.load(std::memory_order_acquire);
}

void SessionService::setSessionInputPolicy(const std::string& deviceId, bool interactive,
                                           bool gamepad, uint32_t displayKey) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    for (auto& [tok, conn] : connections_) {
        (void)tok;
        if (conn.deviceId != deviceId) continue;
        const bool lostInteractive = conn.inputInteractive && !interactive;
        conn.inputInteractive = interactive;
        conn.inputGamepad = gamepad;
        conn.activeDisplayKey = displayKey;
        if (conn.hot != nullptr) {
            ConnectionWrite write(conn, rx_, hot_);
            conn.hot->session.store(sessionWord(conn), std::memory_order_relaxed);
            conn.hot->activeDisplayKey.store(displayKey, std::memory_order_relaxed);
        }
        if (lostInteractive) releaseSessionPointerLocked(conn);
        break;
    }
}

void SessionService::setSessionModeCallback(SessionModeCallback cb) {
    std::lock_guard<TrackedMutex> lk(notifyMtx_);
    sessionModeCb_ = std::move(cb);
}

void SessionService::setClipboardCallback(ClipboardCallback cb) {
    std::lock_guard<TrackedMutex> lk(notifyMtx_);
    clipboardCb_ = std::move(cb);
}

void SessionService::setScreenHost(const ScreenHost& host) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    screenHost_ = host;
    lastScreenAllowed_ = isScreenAllowed();
    lastScreenSupport_ = hostMediaSupport();
}

HostMediaSupport SessionService::hostMediaSupport() const {
    return screenHost_.support ? screenHost_.support() : HostMediaSupport{};
}

bool SessionService::isScreenAllowed() const {
    return screenHost_.allowed && screenHost_.allowed();
}

void SessionService::decideScreenLocked(Connection& conn) {
    conn.screen = conn.screenRequested ? decideScreenGrant(hostMediaSupport(), isScreenAllowed())
                                       : ScreenGrant{};
    if (!conn.screen.granted) {
        conn.screenGrant = 0;
    } else if (conn.screenGrant == 0) {
        conn.screenGrant = ++screenGrantsMade_;
    }
}

uint64_t SessionService::screenGrantOfLocked(const std::string& deviceId) const {
    uint64_t newest = 0;
    for (const auto& [token, conn] : connections_) {
        if (conn.deviceId == deviceId) newest = std::max(newest, conn.screenGrant);
    }
    return newest;
}

uint64_t SessionService::screenGrantOf(const std::string& deviceId) const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    return screenGrantOfLocked(deviceId);
}

std::vector<EndedSession>
SessionService::endedSessionsLocked(const std::vector<std::string>& deviceIds) const {
    std::vector<EndedSession> out;
    for (const std::string& deviceId : deviceIds) {
        if (screenGrantOfLocked(deviceId) == 0) out.push_back({deviceId, screenGrantsMade_});
    }
    return out;
}

static SessionEnding endingFor(uint8_t closeReason) {
    switch (closeReason) {
    case CLOSE_REASON_SHUTDOWN:
        return SessionEnding::Shutdown;
    case CLOSE_REASON_KICKED:
        return SessionEnding::Kicked;
    case CLOSE_REASON_UNPAIRED:
        return SessionEnding::Unpaired;
    default:
        return SessionEnding::Closed;
    }
}

void SessionService::tellSessionsEnded(const std::vector<EndedSession>& ended,
                                       SessionEnding how) const {
    if (screenHost_.sessions == nullptr || ended.empty()) return;
    screenHost_.sessions->onSessionsEnded(ended, how);
}

void SessionService::notifyScreenPolicyChanged() {
    if (redecideScreenGrants() && screenHost_.sessions != nullptr) {
        screenHost_.sessions->onScreenPolicyChanged();
    }
}

bool SessionService::redecideScreenGrants() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const bool allowed = isScreenAllowed();
    const bool switched = allowed != lastScreenAllowed_;
    lastScreenAllowed_ = allowed;
    const HostMediaSupport support = hostMediaSupport();
    const bool changed = switched || !(support == lastScreenSupport_);
    lastScreenSupport_ = support;
    for (auto& [token, conn] : connections_) {
        if (!conn.screenRequested) continue;
        const ScreenGrant before = conn.screen;
        decideScreenLocked(conn);
        const bool redecided = conn.screen.granted != before.granted ||
                               std::string_view(conn.screen.denyReason) != before.denyReason;
        if (!switched && !redecided) continue;
        conn.epoch++;
        publishControllersLocked(conn);
    }
    return changed;
}

void SessionService::notifyScreenEpochMoved() {
    if (screenHost_.notices == nullptr || screenHost_.epoch == nullptr) return;
    std::lock_guard<TrackedMutex> lk(mtx_);
    const uint32_t epoch = screenHost_.epoch->current();
    for (auto& [token, conn] : connections_) {
        if (!conn.screen.granted) continue;
        SessionEndpoint to;
        to.token = token;
        std::memcpy(to.key, conn.sessionKey, CRYPTO_KEY_SIZE);
        to.slot = conn.hot;
        screenHost_.notices->sendScreenState(to, epoch);
    }
}

void SessionService::setActivePadsCallback(ActivePadsCallback cb) {
    std::lock_guard<TrackedMutex> lk(notifyMtx_);
    activePadsCb_ = std::move(cb);
}

void SessionService::setSessionWakeCallback(SessionWakeCallback cb) {
    sessionWakeCb_ = std::move(cb);
}

void SessionService::setBackendFailureCallback(BackendFailureCallback cb) {
    backendFailureCb_ = std::move(cb);
}

void SessionService::notifyActivePads() {
    ActivePadsCallback cb;
    int current = 0;
    {
        std::lock_guard<TrackedMutex> lk(notifyMtx_);
        if (!activePadsCb_) return;
        current = activePads_.load(std::memory_order_acquire);
        if (current == lastNotifiedActivePads_) return;
        lastNotifiedActivePads_ = current;
        cb = activePadsCb_;
    }
    cb(current);
}

void SessionService::drainDeferredCallbacks() {
    PendingClipboardEvent clipEv;
    while (pendingClipboard_->pop(clipEv)) {
        ClipboardCallback cb;
        {
            std::lock_guard<TrackedMutex> lk(notifyMtx_);
            cb = clipboardCb_;
        }
        if (cb) cb(clipEv.token, clipEv.msg);
    }
    PendingSessionModeEvent modeEv;
    while (pendingSessionMode_.pop(modeEv)) {
        SessionModeCallback cb;
        {
            std::lock_guard<TrackedMutex> lk(notifyMtx_);
            cb = sessionModeCb_;
        }
        if (cb) cb(modeEv.token, modeEv.msg);
    }
}

void SessionService::notifySessionWake() {
    if (sessionWakeCb_) sessionWakeCb_();
}

void SessionService::notifyBackendFailure() {
    if (backendFailureCb_) backendFailureCb_();
}

void SessionService::notifyMousePolicyChanged() {
    const bool allowed = isMouseControlAllowed();
    const bool wasAllowed = lastMouseAllowed_.exchange(allowed, std::memory_order_acq_rel);
    if (wasAllowed && !allowed) {
        PointerCommand release;
        release.kind = PointerCommand::Kind::ReleaseAll;
        pointer_.post(release);
    }
}

bool SessionService::isMouseControlAllowed() const noexcept {
    if (!allowMouseControl_.load(std::memory_order_acquire)) return false;
    const MousePolicyFn fn = mousePolicy_.load(std::memory_order_acquire);
    return fn != nullptr ? fn() : true;
}

ControllerAudioPolicy SessionService::audioPolicy() const noexcept {
    return unpackAudioPolicy(audioPolicyBits_.load(std::memory_order_acquire));
}

void SessionService::stageAudioCodecsForSerial(uint32_t serial, bool mic, bool speaker,
                                               bool haptic) {
    if (audioCodecs_ == nullptr || serial == 0 ||
        serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        return;
    }
    if (mic) { mic_.stageDecoder(serial, audioCodecs_->makeMicDecoder()); }
    if (speaker) {
        auto enc = audioCodecs_->makeSpeakerEncoder();
        delete stagedSpeakerEnc_[serial].exchange(enc.release(), std::memory_order_acq_rel);
    }
    if (haptic) {
        auto enc = audioCodecs_->makeHapticEncoder();
        delete stagedHapticEnc_[serial].exchange(enc.release(), std::memory_order_acq_rel);
    }
}

void SessionService::clearStagedAudioCodecsForSerial(uint32_t serial) noexcept {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    mic_.clearStagedDecoder(serial);
    delete stagedSpeakerEnc_[serial].exchange(nullptr, std::memory_order_acq_rel);
    delete stagedHapticEnc_[serial].exchange(nullptr, std::memory_order_acq_rel);
}

uint32_t SessionService::hotMs(std::chrono::steady_clock::time_point now) const noexcept {
    const int64_t delta =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - startedAt_).count();
    const uint64_t shifted = (delta > 0 ? static_cast<uint64_t>(delta) : 0ULL) + 1ULL;
    return static_cast<uint32_t>(std::min<uint64_t>(shifted, uint64_t{RUMBLE_EXP_MAX_FINITE}));
}

template <typename EmitFn>
bool SessionService::drainRumbleTx(RumbleHotState& st, uint32_t gen, bool fromHid,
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

// Internal helpers below assume the caller holds mtx_.

bool SessionService::findBySerialLocked(uint32_t serial, Connection*& outConn,
                                        Controller*& outCtrl) {
    // Linear scan, bounded by the 16-controller cap; not worth a reverse index
    // that must track allocateSerial/releaseSerial.
    for (auto& [tok, conn] : connections_) {
        for (auto& ctrl : conn.controllers) {
            if (ctrl.active && ctrl.serialNo == serial) {
                outConn = &conn;
                outCtrl = &ctrl;
                return true;
            }
        }
    }
    outConn = nullptr;
    outCtrl = nullptr;
    return false;
}

Connection* SessionService::findByDeviceId(const std::string& deviceId) {
    for (auto& [tok, conn] : connections_) {
        if (conn.deviceId == deviceId) return &conn;
    }
    return nullptr;
}

Connection* SessionService::findByConnectionId(const std::string& connectionId) {
    for (auto& [tok, conn] : connections_) {
        if (conn.connectionId == connectionId) return &conn;
    }
    return nullptr;
}

const Connection* SessionService::findByConnectionId(const std::string& connectionId) const {
    for (auto& [tok, conn] : connections_) {
        if (conn.connectionId == connectionId) return &conn;
    }
    return nullptr;
}

void SessionService::retireConnectionLocked(Connection& conn, std::vector<RetiredSerial>& retired) {
    releaseSessionPointerLocked(conn);
    for (auto& ctrl : conn.controllers) {
        if (ctrl.active && ctrl.serialNo != 0) {
            releasePointerLocked(ctrl);
            retired.push_back(retiring(ctrl.serialNo));
            ctrl.active = false;
            ctrl.serialNo = 0;
        }
    }
    adjustActivePadsLocked(conn, -conn.activeControllerCount);
    hot_.retire(conn.slot);
    ConnectionWrite write(conn, rx_, hot_);
    conn.hot->token.store(0, std::memory_order_relaxed);
    const uint8_t cleared[CRYPTO_KEY_SIZE] = {};
    conn.hot->storeKey(cleared);
}

void SessionService::unplugRetired(std::vector<RetiredSerial>& retired) {
    bool failed = false;
    for (RetiredSerial& r : retired) {
        clearStagedAudioCodecsForSerial(r.serial);
        blockingRegion("backend.lifecycle");
        r.unplugged = backend_.unplugDevice(r.serial);
        if (!r.unplugged) failed = true;
    }
    if (failed) notifyBackendFailure();
}

void SessionService::settleRetiredLocked(std::vector<RetiredSerial>& retired) {
    for (const RetiredSerial& r : retired) {
        if (r.unplugged) {
            releaseSerial(r.serial);
            continue;
        }
        quarantineSerial(r.serial, r.backend);
        log_.logMsg(LogLevel::WARN, "service",
                    "Unplug of serial " + std::to_string(r.serial) +
                        " unconfirmed; serial quarantined until the bus closes");
    }
    retired.clear();
}

void SessionService::finishTeardown(std::vector<RetiredSerial>& retired) {
    unplugRetired(retired);
    bool idle = false;
    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        settleRetiredLocked(retired);
        idle = busIdleLocked();
    }
    closeBusIfIdle(idle);
}

uint32_t SessionService::allocateSerial() {
    // Round-robin scan start so a just-freed serial isn't re-plugged while its
    // async PnP removal may still be in flight.
    for (size_t step = 0; step < MAX_BACKEND_CONTROLLERS; step++) {
        size_t i = (serialScanStart_ + step) % MAX_BACKEND_CONTROLLERS;
        if (!serialInUse_[i] && !serialQuarantined_[i]) {
            hidMotors_[i + 1].store(0, std::memory_order_release);
            serialInUse_[i] = true;
            serialScanStart_ = (i + 1) % MAX_BACKEND_CONTROLLERS;
            return static_cast<uint32_t>(i + 1); // 1-based
        }
    }
    return 0;
}

void SessionService::releaseSerial(uint32_t serial) {
    if (serial == 0 || serial > (uint32_t)MAX_BACKEND_CONTROLLERS) return;
    hidMotors_[serial].store(0, std::memory_order_release);
    serialInUse_[serial - 1] = false;
}

// Caller holds topoMtx_ alone, as a backend call needs. A quarantine only
// clears when the bus closes, which a pad of another backend can keep from
// happening for good, so each serial whose unconfirmed unplug the backend has
// since seen through (a helper that answered late, or a new helper that swept
// what a dead one left) is free again here, before the plan hands serials out.
void SessionService::releaseSettledSerials() {
    const std::vector<SettledSerial> settled = backend_.settledSerials();
    if (settled.empty()) return;
    std::lock_guard<TrackedMutex> lk(mtx_);
    for (const SettledSerial& s : settled) {
        const uint32_t serial = s.serial;
        if (serial == 0 || serial > (uint32_t)MAX_BACKEND_CONTROLLERS) continue;
        if (!serialQuarantined_[serial - 1]) continue;
        if (serialQuarantinedBy_[serial - 1] != s.backend) continue;
        serialQuarantined_[serial - 1] = false;
        log_.logMsg(LogLevel::INFO, "service",
                    "Serial " + std::to_string(serial) +
                        "'s unplug has since been seen through; the serial is free again");
    }
}

void SessionService::quarantineSerial(uint32_t serial, const std::string& backend) {
    if (serial == 0 || serial > (uint32_t)MAX_BACKEND_CONTROLLERS) return;
    hidMotors_[serial].store(0, std::memory_order_release);
    serialInUse_[serial - 1] = false;
    serialQuarantined_[serial - 1] = true;
    serialQuarantinedBy_[serial - 1] = backend;
}

// A serial on its way out, named by the backend that owns it now.
SessionService::RetiredSerial SessionService::retiring(uint32_t serial) const {
    return RetiredSerial{serial, false, backend_.backendIdForSerial(serial)};
}

bool SessionService::claimSerialLocked(uint32_t serial) {
    if (serial == 0 || serial > (uint32_t)MAX_BACKEND_CONTROLLERS) return false;
    if (serialInUse_[serial - 1] || serialQuarantined_[serial - 1]) return false;
    hidMotors_[serial].store(0, std::memory_order_release);
    serialInUse_[serial - 1] = true;
    return true;
}

int SessionService::countGlobalActiveControllers() const {
    int total = externalActiveControllers_;
    for (auto& [tok, c] : connections_) { total += c.activeControllerCount; }
    return total;
}

void SessionService::adjustActivePadsLocked(Connection& conn, int delta) {
    conn.activeControllerCount += delta;
    activePads_.fetch_add(delta, std::memory_order_relaxed);
}

bool SessionService::busIdleLocked() const {
    return backend_.isBusOpen() && countGlobalActiveControllers() == 0;
}

void SessionService::closeBusIfIdle(bool idle) {
    if (!idle) return;
    blockingRegion("backend.lifecycle");
    backend_.closeBus();
    std::lock_guard<TrackedMutex> lk(mtx_);
    std::memset(serialQuarantined_, 0, sizeof(serialQuarantined_));
    log_.logMsg(LogLevel::INFO, "service", "Backend bus closed (no active controllers)");
}

uint32_t SessionService::generateUniqueToken() {
    uint32_t token = 0;
    do { token = makeRandomToken(); } while (connections_.count(token) != 0U);
    return token;
}

bool SessionService::reserveSessionLocked(const std::string& deviceId,
                                          const std::string& deviceName, SessionMint& mint) {
    const int slot = hot_.findFree();
    if (slot < 0) {
        log_.logMsg(LogLevel::WARN, "service",
                    "Session refused for " + deviceName + ": all " + std::to_string(MAX_SESSIONS) +
                        " session slots are in use");
        return false;
    }
    Connection& row = mint.row;
    do {
        row.connectionId = CONNECTION_ID_PREFIX + hexEncodeBE32(makeRandomToken());
    } while (findByConnectionId(row.connectionId) != nullptr);
    row.deviceId = deviceId;
    row.hot = &hot_.slots[static_cast<size_t>(slot)];
    row.slot = slot;
    row.row = ++nextRow_;
    row.connectedAt = std::chrono::steady_clock::now();
    return true;
}

void SessionService::mintSessionKeyLocked(const uint8_t pairingKey[CRYPTO_KEY_SIZE],
                                          SessionMint& mint) {
    mint.token = generateUniqueToken();
    const size_t saltLen =
        (mint.saltLen == SESSION_SALT_SIZE_V7) ? SESSION_SALT_SIZE_V7 : SESSION_SALT_SIZE;
    mint.saltLen = saltLen;
    for (size_t i = 0; i < saltLen; i += 4) {
        uint32_t r = makeRandomToken();
        std::memcpy(mint.salt + i, &r, 4);
    }
    if (keyDeriverEx_) {
        keyDeriverEx_(pairingKey, mint.salt, saltLen, mint.token, mint.key);
    } else if (keyDeriver_) {
        keyDeriver_(pairingKey, mint.salt, mint.token, mint.key);
    } else {
        std::memcpy(mint.key, pairingKey, CRYPTO_KEY_SIZE);
    }
}

Connection& SessionService::adoptSessionLocked(Connection* existing, const std::string& deviceName,
                                               SessionMint& mint) {
    if (existing == nullptr) {
        mint.row.token = mint.token;
        Connection& created = connections_.emplace(mint.token, std::move(mint.row)).first->second;
        activeSessions_.store(static_cast<int>(connections_.size()), std::memory_order_seq_cst);
        log_.logMsg(LogLevel::INFO, "service",
                    "Session created for " + deviceName + " (" + created.connectionId + ")");
        return created;
    }
    client_.sendSessionClose(*existing, CLOSE_REASON_REPLACED);
    releaseConnectionPointerLocked(*existing);
    auto node = connections_.extract(existing->token);
    node.key() = mint.token;
    node.mapped().token = mint.token;
    Connection& rotated = connections_.insert(std::move(node)).position->second;
    log_.logMsg(LogLevel::INFO, "service",
                "Session rotated for " + deviceName + " (" + rotated.connectionId + ")");
    return rotated;
}

void SessionService::publishSessionKeyLocked(Connection& conn,
                                             std::chrono::steady_clock::time_point now) {
    HotSlot& hot = *conn.hot;
    hot.token.store(conn.token, std::memory_order_relaxed);
    hot.keyEpoch.store(hot.keyEpoch.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    hot.storeKey(conn.sessionKey);
    hot.txCounter.store(0, std::memory_order_relaxed);
    hot.clientAddr.store(0, std::memory_order_relaxed);
    hot.feedbackPending.store(false, std::memory_order_relaxed);
    hot.lastPacketTicks.store(hotTicks(now), std::memory_order_relaxed);
    hot.row.store(conn.row, std::memory_order_relaxed);
    hot.storeName(conn.deviceName);
}

void SessionService::publishSessionLocked(Connection& conn,
                                          std::chrono::steady_clock::time_point now) {
    ConnectionWrite write(conn, rx_, hot_);
    publishSessionKeyLocked(conn, now);
    write.close();
    hot_.publish(conn.slot, conn.token);
    sendSeededRumbleLocked(conn);
}

void SessionService::publishControllersLocked(Connection& conn) {
    if (controllersPublished(conn)) return;
    ConnectionWrite(conn, rx_, hot_).close();
    sendSeededRumbleLocked(conn);
}

// A line about a connection carries its id: the connection's diagnostics
// document picks its lines by that token, never by the name the client chose.
static std::string connectionLabel(const Connection& conn) {
    return conn.deviceName + " (" + conn.connectionId + ")";
}

void SessionService::resetControllerStreamState(Controller& ctrl) {
    // A (re)plugged controller is a fresh actuator, so the next rumble/colour
    // must not be suppressed as "same as last".
    ctrl.lastRumble = RumbleReport{};
    ctrl.lastRumbleValid = false;
    ctrl.lastRumbleSentAt = {};
    ctrl.lastRumbleExpiresAt = {};
    ctrl.hidRumble = RumbleReport{};
    ctrl.hapticRumble = RumbleReport{};
    ctrl.hapticRumbleSentAt = {};
    ctrl.hapticRumbleExpiresAt = {};
    ctrl.lightbarR = 0;
    ctrl.lightbarG = 0;
    ctrl.lightbarB = 0;
    ctrl.lastLightbarValid = false;
    ctrl.lastTriggerEffects = TriggerEffectsReport{};
    ctrl.lastTriggerEffectsValid = false;
    ctrl.playerLeds = 0;
    ctrl.lastPlayerLedsValid = false;
    ctrl.micLedState = MIC_LED_STATE_OFF;
    ctrl.lastMicLedValid = false;
    ctrl.testHeldLanes = 0;
    ctrl.lastGameOutput = GameOutputKind::None;
    ctrl.lastGameOutputAtMs = 0;
    ctrl.output = GameOutputRecord{};
    ctrl.pluggedAtMs = wallClockMs();
    ctrl.input = satellite::startInputActivity(inputCountFor(ctrl), ctrl.pluggedAtMs);
    ctrl.plugGen = ++nextPlugGen_;
    if (ctrl.plugGen == 0) ctrl.plugGen = ++nextPlugGen_;
    ctrl.pointerStamp = takePointerStampLocked();
    if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        RumbleHotState& st = rumbleHot_[ctrl.serialNo];
        st.hidLevel.store(0, std::memory_order_relaxed);
        st.hapticPacked.store(0, std::memory_order_relaxed);
        st.lastSentPacked.store(0, std::memory_order_relaxed);
        st.hapticSentMs.store(0, std::memory_order_relaxed);
        st.lastSentMs.store(0, std::memory_order_relaxed);
        st.gen.store(ctrl.plugGen, std::memory_order_release);
        feedbackHot_[ctrl.serialNo].reset(ctrl.plugGen);
    }
}

void SessionService::removePadLocked(Connection& conn, Controller& ctrl,
                                     std::vector<RetiredSerial>& retired) {
    log_.logMsg(LogLevel::INFO, "service",
                "Controller #" + std::to_string(ctrl.index) + " removed from " +
                    connectionLabel(conn));
    vacatePadLocked(conn, ctrl, retired);
}

void SessionService::vacatePadLocked(Connection& conn, Controller& ctrl,
                                     std::vector<RetiredSerial>& retired) {
    if (ctrl.serialNo != 0) {
        releasePointerLocked(ctrl);
        retired.push_back(retiring(ctrl.serialNo));
    }
    ctrl.active = false;
    ctrl.serialNo = 0;
    adjustActivePadsLocked(conn, -1);
    conn.epoch++;
}

uint16_t SessionService::activeBitmapLocked(const Connection& conn) const {
    uint16_t bitmap = 0;
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        if (conn.controllers[i].active) bitmap |= static_cast<uint16_t>(1u << i);
    }
    return bitmap;
}

static void fillAppliedState(IGamepadPort& backend, const Controller& ctrl,
                             ControllerApplyResult& out) {
    if (!ctrl.active) {
        out.motionSinkSupportedForType = false;
        out.motionBackendOk = false;
        out.backendId.clear();
        return;
    }
    out.motionSinkSupportedForType = backend.supportsMotionForType(ctrl.controllerType);
    out.motionBackendOk = backend.motionBackendOk(ctrl.serialNo);
    out.backendId = backend.backendIdForSerial(ctrl.serialNo);
}

void SessionService::planPadLocked(const Connection& conn, const ControllerDescriptor& desc,
                                   PadChange& pad) {
    pad.desc = desc;
    if (desc.ctrlIdx >= MAX_CONTROLLERS_PER_CONN) {
        pad.result = APPLY_ERR_INVALID_INDEX;
        return;
    }
    const Controller& ctrl = conn.controllers[desc.ctrlIdx];
    if (desc.type >= CONTROLLER_TYPE_COUNT ||
        !backend_.supportsIdentity(controllerIdentity(desc.type))) {
        pad.result = APPLY_ERR_INVALID_TYPE;
        pad.appliedType = ctrl.active ? ctrl.controllerType : CONTROLLER_TYPE_XBOX;
        return;
    }
    pad.appliedType = desc.type;
    if (!ctrl.active) {
        pad.kind = PadChange::Kind::Add;
        pad.serial = allocateSerial();
        return;
    }
    if (controllerIdentity(desc.type) == ctrl.identity) {
        pad.kind = PadChange::Kind::Update;
        pad.serial = ctrl.serialNo;
        pad.addedMicCap = (ctrl.caps & CAP_MIC) == 0 && (desc.caps & CAP_MIC) != 0;
        pad.addedSpeakerCap = (ctrl.caps & CAP_SPEAKER) == 0 && (desc.caps & CAP_SPEAKER) != 0;
        pad.addedHapticCap =
            (ctrl.caps & CAP_HAPTIC_AUDIO) == 0 && (desc.caps & CAP_HAPTIC_AUDIO) != 0;
        return;
    }
    pad.kind = PadChange::Kind::Replug;
    if (!backend_.isBusOpen()) return;
    pad.serial = allocateSerial();
    if (pad.serial != 0) return;
    pad.kind = PadChange::Kind::ReplugInPlace;
    pad.retiring = ctrl.serialNo;
    pad.waits = true;
}

SessionService::PadChange SessionService::planRemoval(uint8_t ctrlIdx) {
    PadChange pad;
    pad.kind = PadChange::Kind::Remove;
    pad.desc.ctrlIdx = ctrlIdx;
    return pad;
}

void SessionService::deferUnservedAdds(TopologyChange& change) {
    bool retires = false;
    for (const PadChange& pad : change.pads) {
        const bool swaps = pad.kind == PadChange::Kind::Replug && pad.serial != 0;
        retires = retires || swaps || pad.kind == PadChange::Kind::ReplugInPlace ||
                  pad.kind == PadChange::Kind::Remove;
    }
    for (PadChange& pad : change.pads) {
        if (pad.kind == PadChange::Kind::Add && pad.serial == 0) pad.waits = retires;
    }
}

std::vector<ControllerDescriptor>
SessionService::dedupDescriptors(const std::vector<ControllerDescriptor>& descriptors) {
    std::vector<ControllerDescriptor> deduped;
    for (const auto& d : descriptors) {
        bool replaced = false;
        for (auto& existing : deduped) {
            if (existing.ctrlIdx == d.ctrlIdx) {
                existing = d;
                replaced = true;
                break;
            }
        }
        if (!replaced) deduped.push_back(d);
    }
    return deduped;
}

void SessionService::planSessionPadsLocked(const Connection& conn,
                                           const std::vector<ControllerDescriptor>& desired,
                                           TopologyChange& change) {
    bool kept[MAX_CONTROLLERS_PER_CONN] = {};
    for (const auto& d : desired) {
        if (d.ctrlIdx < MAX_CONTROLLERS_PER_CONN) kept[d.ctrlIdx] = true;
    }
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        if (conn.controllers[i].active && !kept[i]) {
            change.pads.push_back(planRemoval(static_cast<uint8_t>(i)));
        }
    }
    for (const auto& d : desired) {
        change.pads.emplace_back();
        planPadLocked(conn, d, change.pads.back());
    }
    deferUnservedAdds(change);
}

bool SessionService::plugsInRound(const PadChange& pad, bool secondRound) {
    const bool plugs = pad.kind == PadChange::Kind::Add || pad.kind == PadChange::Kind::Replug ||
                       pad.kind == PadChange::Kind::ReplugInPlace;
    return plugs && pad.serial != 0 && pad.waits == secondRound;
}

void SessionService::plugPads(TopologyChange& change, bool secondRound) {
    if (!secondRound && audioCodecs_ != nullptr) {
        for (const PadChange& pad : change.pads) {
            if (pad.kind == PadChange::Kind::Update && pad.serial != 0 &&
                (pad.addedMicCap || pad.addedSpeakerCap || pad.addedHapticCap)) {
                stageAudioCodecsForSerial(pad.serial, pad.addedMicCap, pad.addedSpeakerCap,
                                          pad.addedHapticCap);
            }
        }
    }
    bool wanted = false;
    for (const PadChange& pad : change.pads) wanted = wanted || plugsInRound(pad, secondRound);
    if (!wanted) return;
    if (!backend_.isBusOpen()) {
        blockingRegion("backend.lifecycle");
        if (backend_.ensureBusOpen()) change.busReopened = true;
    }
    const bool busOpen = backend_.isBusOpen();
    bool failed = !busOpen;
    for (PadChange& pad : change.pads) {
        if (!plugsInRound(pad, secondRound)) continue;
        pad.busDown = !busOpen;
        if (!busOpen) continue;
        blockingRegion("backend.lifecycle");
        pad.plugged = backend_.pluginDevicePreferring(pad.serial, controllerIdentity(pad.desc.type),
                                                      pad.desc.preferredBackend);
        if (pad.plugged) {
            stageAudioCodecsForSerial(pad.serial, (pad.desc.caps & CAP_MIC) != 0,
                                      (pad.desc.caps & CAP_SPEAKER) != 0,
                                      (pad.desc.caps & CAP_HAPTIC_AUDIO) != 0);
        } else {
            failed = true;
        }
    }
    if (failed) notifyBackendFailure();
}

void SessionService::commitPadsLocked(Connection& conn, TopologyChange& change, bool secondRound) {
    if (change.busReopened) {
        change.busReopened = false;
        std::memset(serialQuarantined_, 0, sizeof(serialQuarantined_));
        log_.logMsg(LogLevel::INFO, "service", "Backend bus opened on demand");
    }
    for (PadChange& pad : change.pads) {
        if (secondRound && !pad.waits) continue;
        commitPadLocked(conn, pad, change.retired, secondRound);
    }
}

void SessionService::commitPadLocked(Connection& conn, PadChange& pad,
                                     std::vector<RetiredSerial>& retired, bool secondRound) {
    if (pad.kind == PadChange::Kind::Refuse) return;
    Controller& ctrl = conn.controllers[pad.desc.ctrlIdx];
    if (pad.kind == PadChange::Kind::Update) {
        updatePadLocked(ctrl, pad.desc);
    } else if (pad.kind == PadChange::Kind::Remove) {
        removePadLocked(conn, ctrl, retired);
    } else if (pad.kind == PadChange::Kind::Replug) {
        replugPadLocked(conn, ctrl, pad, retired);
    } else if (pad.kind == PadChange::Kind::ReplugInPlace && !secondRound) {
        vacatePadLocked(conn, ctrl, retired);
    } else if (pad.kind == PadChange::Kind::ReplugInPlace) {
        refitPadLocked(conn, ctrl, pad);
    } else if (secondRound || !pad.waits) {
        addPadLocked(conn, ctrl, pad);
    }
}

void SessionService::updatePadLocked(Controller& ctrl, const ControllerDescriptor& desc) {
    const uint8_t mode = safeTouchpadMode(desc.touchpadMode);
    if (mode != ctrl.touchpadMode) releasePointerLocked(ctrl);
    ctrl.controllerType = desc.type;
    ctrl.requestedType = desc.type;
    ctrl.caps = desc.caps;
    ctrl.touchpadMode = mode;
    ctrl.preferredBackend = desc.preferredBackend;
}

void SessionService::takeDescriptorLocked(Controller& ctrl, const ControllerDescriptor& desc) {
    ctrl.controllerType = desc.type;
    ctrl.requestedType = desc.type;
    ctrl.identity = controllerIdentity(desc.type);
    ctrl.caps = desc.caps;
    ctrl.touchpadMode = safeTouchpadMode(desc.touchpadMode);
    ctrl.preferredBackend = desc.preferredBackend;
    resetControllerStreamState(ctrl);
}

void SessionService::bindPadLocked(Connection& conn, Controller& ctrl, const PadChange& pad) {
    ctrl.index = pad.desc.ctrlIdx;
    ctrl.serialNo = pad.serial;
    ctrl.active = true;
    takeDescriptorLocked(ctrl, pad.desc);
    seedRumbleLocked(ctrl);
    adjustActivePadsLocked(conn, 1);
    conn.epoch++;
}

void SessionService::addPadLocked(Connection& conn, Controller& ctrl, PadChange& pad) {
    if (pad.plugged) {
        bindPadLocked(conn, ctrl, pad);
        log_.logMsg(LogLevel::INFO, "service",
                    "Controller #" + std::to_string(pad.desc.ctrlIdx) + " plugged as " +
                        controllerTypeLabel(pad.desc.type) + " (serial " +
                        std::to_string(pad.serial) + ") for " + connectionLabel(conn));
        return;
    }
    releaseSerial(pad.serial);
    if (pad.serial == 0) {
        pad.result = APPLY_ERR_NO_SLOTS;
    } else if (pad.busDown) {
        log_.logMsg(LogLevel::ERR, "service", "Controller apply failed: backend bus unavailable");
        pad.result = APPLY_ERR_BACKEND_UNAVAIL;
    } else {
        pad.result = APPLY_ERR_PLUGIN_FAIL;
    }
}

void SessionService::replugPadLocked(Connection& conn, Controller& ctrl, PadChange& pad,
                                     std::vector<RetiredSerial>& retired) {
    conn.epoch++;
    if (!pad.plugged) {
        pad.result = APPLY_ERR_REPLUG_FAIL;
        pad.appliedType = ctrl.controllerType;
        ctrl.requestedType = pad.desc.type;
        if (pad.serial == 0) return;
        releaseSerial(pad.serial);
        log_.logMsg(LogLevel::ERR, "service",
                    "Failed to replug controller #" + std::to_string(pad.desc.ctrlIdx) + " as " +
                        controllerTypeLabel(pad.desc.type) + "; keeping existing " +
                        controllerTypeLabel(ctrl.controllerType));
        return;
    }
    releasePointerLocked(ctrl);
    retired.push_back(retiring(ctrl.serialNo));
    ctrl.serialNo = pad.serial;
    takeDescriptorLocked(ctrl, pad.desc);
    seedRumbleLocked(ctrl);
    log_.logMsg(LogLevel::INFO, "service",
                "Replugged controller #" + std::to_string(pad.desc.ctrlIdx) + " as " +
                    controllerTypeLabel(pad.desc.type) + " (serial " +
                    std::to_string(ctrl.serialNo) + ")");
}

void SessionService::refitPadLocked(Connection& conn, Controller& ctrl, PadChange& pad) {
    const std::string index = std::to_string(pad.desc.ctrlIdx);
    if (pad.plugged) {
        bindPadLocked(conn, ctrl, pad);
        log_.logMsg(LogLevel::INFO, "service",
                    "Replugged controller #" + index + " as " + controllerTypeLabel(pad.desc.type) +
                        " (serial " + std::to_string(pad.serial) + ")");
        return;
    }
    releaseSerial(pad.serial);
    pad.result = APPLY_ERR_PLUGIN_FAIL;
    log_.logMsg(LogLevel::ERR, "service",
                pad.serial == 0
                    ? "Replug fallback failed to unplug controller #" + index + "; slot lost"
                    : "Replug fallback plug failed for controller #" + index + "; slot lost");
}

bool SessionService::allocateWaitingLocked(TopologyChange& change) {
    bool waiting = false;
    for (PadChange& pad : change.pads) {
        if (pad.kind != PadChange::Kind::ReplugInPlace) continue;
        waiting = true;
        pad.serial = claimSerialLocked(pad.retiring) ? pad.retiring : allocateSerial();
    }
    for (PadChange& pad : change.pads) {
        if (pad.kind != PadChange::Kind::Add || !pad.waits) continue;
        waiting = true;
        pad.serial = allocateSerial();
    }
    return waiting;
}

void SessionService::convergePads(Connection& conn, TopologyChange& change) {
    plugPads(change, false);
    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        commitPadsLocked(conn, change, false);
        publishControllersLocked(conn);
    }
    settlePadChange(conn, change);
}

void SessionService::settlePadChange(Connection& conn, TopologyChange& change) {
    unplugRetired(change.retired);
    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        settleRetiredLocked(change.retired);
        if (!allocateWaitingLocked(change)) return;
    }
    plugPads(change, true);
    std::lock_guard<TrackedMutex> lk(mtx_);
    commitPadsLocked(conn, change, true);
    publishControllersLocked(conn);
}

ControllerApplyResult SessionService::applyResultLocked(const Connection& conn,
                                                        const PadChange& pad) const {
    ControllerApplyResult out;
    out.ctrlIdx = pad.desc.ctrlIdx;
    out.result = pad.result;
    out.appliedType = pad.appliedType;
    if (pad.desc.ctrlIdx < MAX_CONTROLLERS_PER_CONN) {
        fillAppliedState(backend_, conn.controllers[pad.desc.ctrlIdx], out);
    }
    return out;
}

SessionUpsertResult
SessionService::upsertSession(const std::string& deviceId, const std::string& deviceName,
                              const std::string& clientIP, const CryptoKey& pairingKey,
                              const std::vector<ControllerDescriptor>& descriptors,
                              bool requestMouseControl, int protocolVersion, bool requestScreen,
                              bool requestKeyboardControl, bool requestClipboard) {
    SessionUpsertResult res;
    std::vector<EndedSession> withoutGrant;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        releaseSettledSerials();
        const std::vector<ControllerDescriptor> desired = dedupDescriptors(descriptors);
        SessionMint mint;
        mint.saltLen =
            (protocolVersion >= PROTOCOL_VERSION_V7) ? SESSION_SALT_SIZE_V7 : SESSION_SALT_SIZE;
        TopologyChange change;
        Connection* conn = nullptr;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            conn = findByDeviceId(deviceId);
            if (conn == nullptr && !reserveSessionLocked(deviceId, deviceName, mint)) {
                res.error = UPSERT_ERROR_TOO_MANY_SESSIONS;
                return res;
            }
            mintSessionKeyLocked(pairingKey.data(), mint);
            planSessionPadsLocked(conn != nullptr ? *conn : mint.row, desired, change);
        }
        plugPads(change, false);
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            const auto now = std::chrono::steady_clock::now();
            conn = &adoptSessionLocked(conn, deviceName, mint);
            conn->deviceName = deviceName;
            conn->clientIP = clientIP;
            conn->sessionSaltLen = mint.saltLen;
            std::memcpy(conn->sessionSalt, mint.salt, mint.saltLen);
            std::memcpy(conn->sessionKey, mint.key, CRYPTO_KEY_SIZE);
            conn->graceUntil = now + std::chrono::seconds(REST_LIVENESS_GRACE_SEC);
            conn->protocolVersion = protocolVersion;
            const bool pointerSupported = backend_.supportsRelativeMouse();
            const bool pointerAllowed = isMouseControlAllowed();
            conn->mouseControlRequested = requestMouseControl;
            conn->mouseControlGranted = requestMouseControl && pointerSupported && pointerAllowed;
            const bool kbdSupported = backend_.supportsKeyboard();
            const bool kbdAllowed = isKeyboardControlAllowed();
            conn->keyboardControlRequested =
                requestKeyboardControl && protocolVersion >= PROTOCOL_VERSION_V7;
            conn->keyboardControlGranted =
                conn->keyboardControlRequested && kbdSupported && kbdAllowed;
            conn->clipboardRequested = requestClipboard && protocolVersion >= PROTOCOL_VERSION_V7;
            conn->clipboardGranted = conn->clipboardRequested && isClipboardSyncAllowed();
            conn->screenRequested = requestScreen && protocolVersion >= PROTOCOL_VERSION_SCREEN;
            decideScreenLocked(*conn);
            commitPadsLocked(*conn, change, false);
            publishSessionLocked(*conn, now);
        }
        settlePadChange(*conn, change);
        bool idle = false;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            res.ok = true;
            res.connectionId = conn->connectionId;
            res.token = conn->token;
            res.sessionSaltLen = conn->sessionSaltLen;
            std::memcpy(res.sessionSalt, conn->sessionSalt, conn->sessionSaltLen);
            res.epoch = conn->epoch;
            res.maxControllers = MAX_BACKEND_CONTROLLERS;
            res.protocolVersion = conn->protocolVersion;
            res.mouseControlGranted = conn->mouseControlGranted;
            if (requestMouseControl && !conn->mouseControlGranted) {
                res.mouseControlDenyReason = !backend_.supportsRelativeMouse()
                                                 ? HOST_FEATURE_DENY_NOT_SUPPORTED
                                                 : HOST_FEATURE_DENY_DISABLED_BY_HOST;
            }
            res.keyboardControlRequested = conn->keyboardControlRequested;
            res.keyboardControlGranted = conn->keyboardControlGranted;
            if (conn->keyboardControlRequested && !conn->keyboardControlGranted) {
                res.keyboardControlDenyReason = !backend_.supportsKeyboard()
                                                    ? HOST_FEATURE_DENY_NOT_SUPPORTED
                                                    : HOST_FEATURE_DENY_DISABLED_BY_HOST;
            }
            res.clipboardRequested = conn->clipboardRequested;
            res.clipboardGranted = conn->clipboardGranted;
            if (conn->clipboardRequested && !conn->clipboardGranted) {
                res.clipboardDenyReason = HOST_FEATURE_DENY_DISABLED_BY_HOST;
            }
            res.screenRequested = conn->screenRequested;
            res.screen = conn->screen;
            withoutGrant = endedSessionsLocked({deviceId});
            for (const PadChange& pad : change.pads) {
                if (pad.kind == PadChange::Kind::Remove) continue;
                res.controllers.push_back(applyResultLocked(*conn, pad));
            }
            idle = busIdleLocked();
        }
        closeBusIfIdle(idle);
    }
    if (screenHost_.sessions != nullptr) {
        for (const EndedSession& session : withoutGrant) {
            screenHost_.sessions->onScreenGrantLost(session);
        }
    }
    notifySessionWake();
    notifyActivePads();
    return res;
}

bool SessionService::applyController(const std::string& connectionId, const std::string& deviceId,
                                     const ControllerDescriptor& desc,
                                     ControllerApplyResult& outResult, uint16_t& outEpoch) {
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        releaseSettledSerials();
        TopologyChange change;
        Connection* conn = nullptr;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            conn = findByConnectionId(connectionId);
            if (conn == nullptr || conn->deviceId != deviceId) return false;
            change.pads.emplace_back();
            planPadLocked(*conn, desc, change.pads.back());
            deferUnservedAdds(change);
        }
        convergePads(*conn, change);
        bool idle = false;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            outResult = applyResultLocked(*conn, change.pads.front());
            outEpoch = conn->epoch;
            idle = busIdleLocked();
        }
        closeBusIfIdle(idle);
    }
    notifyActivePads();
    return true;
}

bool SessionService::removeController(const std::string& connectionId, const std::string& deviceId,
                                      uint8_t ctrlIdx, uint16_t& outEpoch) {
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        TopologyChange change;
        Connection* conn = nullptr;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            conn = findByConnectionId(connectionId);
            if (conn == nullptr || conn->deviceId != deviceId) return false;
            const bool present =
                ctrlIdx < MAX_CONTROLLERS_PER_CONN && conn->controllers[ctrlIdx].active;
            if (present) change.pads.push_back(planRemoval(ctrlIdx));
        }
        convergePads(*conn, change);
        bool idle = false;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            outEpoch = conn->epoch;
            idle = busIdleLocked();
        }
        closeBusIfIdle(idle);
    }
    notifyActivePads();
    return true;
}

SessionService::SessionView SessionService::getSessionView(const std::string& connectionId,
                                                           const std::string& deviceId) const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    SessionView view;
    const Connection* conn = findByConnectionId(connectionId);
    if (conn == nullptr) return view;
    if (!deviceId.empty() && conn->deviceId != deviceId) return view;
    view.found = true;
    view.connectionId = conn->connectionId;
    view.deviceId = conn->deviceId;
    view.epoch = conn->epoch;
    const bool pointerAllowed = isMouseControlAllowed();
    view.mouseControlGranted = conn->mouseControlGranted && pointerAllowed;
    if (conn->mouseControlRequested && !view.mouseControlGranted) {
        view.mouseControlDenyReason = !backend_.supportsRelativeMouse()
                                          ? HOST_FEATURE_DENY_NOT_SUPPORTED
                                          : HOST_FEATURE_DENY_DISABLED_BY_HOST;
    }
    view.keyboardControlRequested = conn->keyboardControlRequested;
    view.keyboardControlGranted = conn->keyboardControlGranted && isKeyboardControlAllowed();
    if (conn->keyboardControlRequested && !view.keyboardControlGranted) {
        view.keyboardControlDenyReason = !backend_.supportsKeyboard()
                                             ? HOST_FEATURE_DENY_NOT_SUPPORTED
                                             : HOST_FEATURE_DENY_DISABLED_BY_HOST;
    }
    view.clipboardRequested = conn->clipboardRequested;
    view.clipboardGranted = conn->clipboardGranted && isClipboardSyncAllowed();
    if (conn->clipboardRequested && !view.clipboardGranted) {
        view.clipboardDenyReason = HOST_FEATURE_DENY_DISABLED_BY_HOST;
    }
    view.screenRequested = conn->screenRequested;
    view.screen = conn->screen;
    view.protocolVersion = conn->protocolVersion;
    for (const auto& ctrl : conn->controllers) {
        if (!ctrl.active) continue;
        SessionView::CtrlView cv;
        cv.ctrlIdx = ctrl.index;
        cv.appliedType = ctrl.controllerType;
        cv.caps = ctrl.caps;
        cv.touchpadMode = ctrl.touchpadMode;
        cv.motionSinkSupportedForType = backend_.supportsMotionForType(ctrl.controllerType);
        cv.motionBackendOk = backend_.motionBackendOk(ctrl.serialNo);
        cv.backendId = backend_.backendIdForSerial(ctrl.serialNo);
        cv.preferredBackend = ctrl.preferredBackend;
        view.controllers.push_back(cv);
    }
    return view;
}

int SessionService::closeSessionById(const std::string& connectionId, const std::string& deviceId,
                                     uint8_t reason, bool notify) {
    int removed = 0;
    std::vector<EndedSession> ended;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        std::vector<RetiredSerial> retired;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            Connection* conn = findByConnectionId(connectionId);
            if (conn == nullptr) return -1;
            if (!deviceId.empty() && conn->deviceId != deviceId) return -1;
            const std::string endedDevice = conn->deviceId;

            if (notify) client_.sendSessionClose(*conn, reason);
            removed = conn->activeControllerCount;
            log_.logMsg(LogLevel::INFO, "service",
                        "Connection closed for " + connectionLabel(*conn) + ": " +
                            std::to_string(removed) + " controllers removed, " +
                            closeReasonName(reason));
            const uint32_t token = conn->token;
            retireConnectionLocked(*conn, retired);
            connections_.erase(token);
            ended = endedSessionsLocked({endedDevice});
            activeSessions_.store(static_cast<int>(connections_.size()), std::memory_order_seq_cst);
        }
        finishTeardown(retired);
    }
    tellSessionsEnded(ended, endingFor(reason));
    notifyActivePads();
    return removed;
}

int SessionService::closeSessionsForDevice(const std::string& deviceId, uint8_t reason) {
    int closed = 0;
    std::vector<EndedSession> ended;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        std::vector<RetiredSerial> retired;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            for (auto it = connections_.begin(); it != connections_.end();) {
                if (it->second.deviceId == deviceId) {
                    client_.sendSessionClose(it->second, reason);
                    log_.logMsg(LogLevel::INFO, "service",
                                "Connection closed for " + connectionLabel(it->second) + ": " +
                                    closeReasonName(reason));
                    retireConnectionLocked(it->second, retired);
                    it = connections_.erase(it);
                    closed++;
                } else {
                    ++it;
                }
            }
            ended = endedSessionsLocked({deviceId});
            if (closed > 0) {
                activeSessions_.store(static_cast<int>(connections_.size()),
                                      std::memory_order_seq_cst);
            }
        }
        if (closed > 0) finishTeardown(retired);
    }
    if (closed > 0 || reason == CLOSE_REASON_UNPAIRED) {
        tellSessionsEnded(ended, endingFor(reason));
    }
    if (closed > 0) notifyActivePads();
    return closed;
}

void SessionService::closeAllSessions(uint8_t reason) {
    std::vector<EndedSession> ended;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        std::vector<RetiredSerial> retired;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            for (auto& [tok, conn] : connections_) {
                client_.sendSessionClose(conn, reason);
                ended.push_back({conn.deviceId, screenGrantsMade_});
            }
            for (auto& [tok, conn] : connections_) { retireConnectionLocked(conn, retired); }
            connections_.clear();
            activeSessions_.store(0, std::memory_order_seq_cst);
        }
        unplugRetired(retired);
        bool idle = false;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            settleRetiredLocked(retired);
            for (size_t i = 0; i < MAX_BACKEND_CONTROLLERS; ++i) {
                serialInUse_[i] = externalSerial_[i];
            }
            std::memset(serialQuarantined_, 0, sizeof(serialQuarantined_));
            idle = busIdleLocked();
        }
        closeBusIfIdle(idle);
    }
    tellSessionsEnded(ended, endingFor(reason));
    notifyActivePads();
}

bool SessionService::handleGamepadData(uint32_t token, uint8_t ctrlIdx, const InputReport& input) {
    rx_.enter();
    const bool ok = submitHotFrame(token, ctrlIdx, input, false, 0, 0);
    rx_.exit();
    return ok;
}

void SessionService::handleHeartbeat(uint32_t token) { answerHeartbeat(token, nullptr); }

void SessionService::handleHeartbeat(uint32_t token, uint32_t clientScreenEpoch) {
    answerHeartbeat(token, &clientScreenEpoch);
}

void SessionService::answerHeartbeat(uint32_t token, const uint32_t* clientScreenEpoch) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index >= 0) {
        HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
        SessionEndpoint to;
        to.slot = &slot;
        uint32_t slotToken = 0;
        uint32_t session = 0;
        uint16_t bitmap = 0;
        const bool stable = slot.read([&] {
            slotToken = slot.token.load(std::memory_order_relaxed);
            session = slot.session.load(std::memory_order_relaxed);
            slot.loadKey(to.key);
            bitmap = 0;
            for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
                const uint32_t word = slot.ctrl[i].load(std::memory_order_relaxed);
                if ((word & HOT_CTRL_ACTIVE) != 0) bitmap |= static_cast<uint16_t>(1u << i);
            }
        });
        if (stable && slotToken == token) {
            to.token = token;
            const int total = activePads_.load(std::memory_order_relaxed);
            client_.sendHeartbeatAck(to, backend_.isBusOpen(), static_cast<uint8_t>(total),
                                     hotSessionEpoch(session), bitmap);
            if (clientScreenEpoch != nullptr && hotSessionScreen(session) &&
                screenHost_.epoch != nullptr && screenHost_.notices != nullptr) {
                const uint32_t epoch = screenHost_.epoch->current();
                if (epoch != *clientScreenEpoch) screenHost_.notices->sendScreenState(to, epoch);
            }
        }
    }
    rx_.exit();
}

void SessionService::handleRumbleFromBackend(const uint32_t serial, const RumbleReport& report,
                                             const uint16_t wireDurationMs) {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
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
    if (!readAudioTarget(serial, target)) return;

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
        const EndpointRead read = readAudioEndpoint(serial, target.gen, to, ctrlIdx);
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

bool SessionService::forwardRumbleLocked(Connection& conn, Controller& ctrl,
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

void SessionService::seedRumbleLocked(Controller& ctrl) {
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

void SessionService::sendSeededRumbleLocked(Connection& conn) {
    for (Controller& ctrl : conn.controllers) {
        const bool held = ctrl.hidRumble.strongMagnitude != 0 || ctrl.hidRumble.weakMagnitude != 0;
        if (ctrl.active && held && !ctrl.lastRumbleValid) {
            forwardRumbleLocked(conn, ctrl, RUMBLE_WIRE_DURATION_MS, false);
        }
    }
}

void SessionService::refreshIdleInput() {
    backend_.refreshIdleInput();
    drainDeferredCallbacks();
    notifyAudioPolicyChanged();
    notifyMousePolicyChanged();
    notifyScreenPolicyChanged();
    if (pointer_.retryPending()) pointer_.post(PointerCommand{});
}

void SessionService::recheckDrivers() {
    backend_.recheckDrivers();
    vacateLostPads();
}

// The topology change for a pad the backend lost: commit and publish under the
// state lock, then the unplug, settle and bus close of any teardown. The list
// is read under the topology lock, so no PUT can free a lost serial and plug a
// fresh pad on it between the read and the vacate.
void SessionService::vacateLostPads() {
    if (!backend_.anyLost()) return;
    bool vacated = false;
    {
        std::unique_lock<TrackedMutex> topo(topoMtx_, std::try_to_lock);
        if (!topo.owns_lock()) return;
        const std::vector<uint32_t> lost = backend_.lostSerials();
        if (lost.empty()) return;
        std::vector<RetiredSerial> retired;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            for (const uint32_t serial : lost) vacateLostPadLocked(serial, retired);
        }
        if (!retired.empty()) {
            finishTeardown(retired);
            vacated = true;
        }
    }
    if (vacated) {
        notifyBackendFailure();
        notifyActivePads();
    }
}

void SessionService::vacateLostPadLocked(uint32_t serial, std::vector<RetiredSerial>& retired) {
    Connection* conn = nullptr;
    Controller* ctrl = nullptr;
    if (!findBySerialLocked(serial, conn, ctrl)) return;
    log_.logMsg(LogLevel::WARN, "service",
                "Controller #" + std::to_string(ctrl->index) + " of " + connectionLabel(*conn) +
                    " lost its virtual device; Satellite unplugs it so " + conn->deviceName +
                    " plugs it again");
    vacatePadLocked(*conn, *ctrl, retired);
    publishControllersLocked(*conn);
}

int SessionService::refreshRumble() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    int sent = 0;
    for (auto& [token, conn] : connections_) {
        std::atomic<bool>& pending = conn.hot->feedbackPending;
        if (pending.load(std::memory_order_acquire) &&
            pending.exchange(false, std::memory_order_acq_rel)) {
            resendFeedbackStateLocked(conn);
        }
        for (auto& ctrl : conn.controllers) {
            if (!ctrl.active || ctrl.serialNo == 0) continue;
            const bool testHoldOver = ctrl.testHeldLanes != 0 && now >= ctrl.testHoldEndsAt;
            if (testHoldOver) giveBackTestHoldLocked(conn, ctrl);
            RumbleHotState& hotSt = rumbleHot_[ctrl.serialNo];
            const bool hotMatches = hotSt.gen.load(std::memory_order_acquire) == ctrl.plugGen;
            const uint32_t hidMotors = hotMatches ? hotSt.hidLevel.load(std::memory_order_acquire)
                                                  : packMotors(ctrl.hidRumble);
            const bool hidHeld = hidMotors != 0U;
            const uint32_t nowMs = hotMs(now);
            if (hidHeld) {
                ctrl.hidRumble.strongMagnitude = static_cast<uint16_t>(hidMotors);
                ctrl.hidRumble.weakMagnitude = static_cast<uint16_t>(hidMotors >> 16U);
                // The game still writes this level; keep the client's motors
                // running across its duration boundary.
                const uint32_t lastMs =
                    hotMatches ? hotSt.lastSentMs.load(std::memory_order_acquire) : 0U;
                const bool refreshDue =
                    (hotMatches && lastMs != 0U)
                        ? (nowMs >= lastMs &&
                           (nowMs - lastMs) >= static_cast<uint32_t>(RUMBLE_REFRESH_MS))
                        : (now - ctrl.lastRumbleSentAt >=
                           std::chrono::milliseconds(RUMBLE_REFRESH_MS));
                if (refreshDue) {
                    if (forwardRumbleLocked(conn, ctrl, RUMBLE_WIRE_DURATION_MS, /*force=*/true)) {
                        sent++;
                    }
                }
                continue;
            }
            // No HID source. A haptic reduction whose stream ended without a
            // silent window leaves its last level in the coalesce cache; once
            // it has expired, the mixed value is zero and the stop goes out
            // (an already-zero cache coalesces to nothing).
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

bool SessionService::readPad(uint32_t token, uint8_t ctrlIdx, PadRead& out) const {
    const int index = hot_.find(token);
    if (index < 0) return false;
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    const bool knownIdx = ctrlIdx < MAX_CONTROLLERS_PER_CONN;
    uint32_t slotToken = 0;
    uint32_t word = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        out.keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        out.session = slot.session.load(std::memory_order_relaxed);
        out.row = slot.row.load(std::memory_order_relaxed);
        if (!knownIdx) return;
        word = slot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
        out.info = slot.padInfo[ctrlIdx].load(std::memory_order_relaxed);
        out.gen = slot.padGen[ctrlIdx].load(std::memory_order_relaxed);
        out.stamp = slot.padStamp[ctrlIdx].load(std::memory_order_relaxed);
    });
    if (!stable || slotToken != token) return false;
    out.slot = index;
    out.serial = word & HOT_CTRL_SERIAL_MASK;
    out.active = (word & HOT_CTRL_ACTIVE) != 0 && out.serial >= 1 &&
                 out.serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS);
    return true;
}

void SessionService::noteRxWrite() {
#ifdef SATELLITE_BUILD_TESTS
    const std::thread::id owner = rxOwnerForTest_.load(std::memory_order_relaxed);
    if (owner != std::thread::id{} && owner != std::this_thread::get_id()) {
        foreignRxWrites_.fetch_add(1, std::memory_order_relaxed);
    }
#endif
}

RxPad& SessionService::rxPadFor(const PadRead& pad) {
    RxPad& rx = rxPads_[pad.serial];
    if (rx.ownGen == pad.gen) return rx;
    noteRxWrite();
    rx.ownGen = pad.gen;
    rx.ownFlags = 0;
    rx.micWindowStart = 0;
    rx.micPacketsInWindow = 0;
    rx.beginWrite();
    rx.gen.store(pad.gen, std::memory_order_relaxed);
    rx.flags.store(0, std::memory_order_relaxed);
    rx.endWrite();
    return rx;
}

bool SessionService::sessionName(int slot, uint32_t keyEpoch, std::string& out) const {
    const HotSlot& hot = hot_.slots[static_cast<size_t>(slot)];
    uint32_t epoch = 0;
    const bool stable = hot.read([&] {
        epoch = hot.keyEpoch.load(std::memory_order_relaxed);
        out = hot.loadName();
    });
    return stable && epoch == keyEpoch;
}

bool SessionService::handleMotionData(uint32_t token, uint8_t ctrlIdx, const MotionReport& report) {
    rx_.enter();
    PadRead pad;
    bool delivered = false;
    if (readPad(token, ctrlIdx, pad) && pad.active) {
        // Deliberately do NOT gate on ctrl.motionCapable() (CAP_MOTION): the
        // protocol says motion is best-effort and the receiver MUST accept
        // MSG_MOTION even from a dish that never advertised the cap. A backend
        // without an IMU surface returning false is not an error.
        delivered = backend_.submitMotion(pad.serial, report);
        noteRxWrite();
        publishRxMotion(rxPadFor(pad), report, delivered);
    }
    rx_.exit();
    return delivered;
}

bool SessionService::handleTouchpadData(uint32_t token, uint8_t ctrlIdx,
                                        const TouchpadReport& report) {
    rx_.enter();
    PadRead pad;
    if (!readPad(token, ctrlIdx, pad) || !pad.active) {
        rx_.exit();
        return false;
    }
    const uint8_t mode = hotPadMode(pad.info);

    // Cache for the web-UI debug pane regardless of routing mode / backend.
    noteRxWrite();
    publishRxTouchpad(rxPadFor(pad), report, mode, pad.keyEpoch);

    bool ok = false;
    switch (mode) {
    case TOUCHPAD_MODE_OFF:
        break;

    case TOUCHPAD_MODE_MOUSE:
        // Host-input streams are only valid for session-granted features and
        // while the host's allowMouseControl switch is on; ungranted streams
        // are dropped (cached above for the debug pane).
        if (hotSessionMouse(pad.session) && hotSessionInputInteractive(pad.session) &&
            isMouseControlAllowed()) {
            PointerFrame frame;
            frame.serial = pad.serial;
            frame.stamp = pad.stamp;
            frame.slot = pad.slot;
            frame.row = pad.row;
            frame.report = report;
            ok = pointer_.pushFrame(frame);
        }
        break;

    case TOUCHPAD_MODE_DS4:
    default:
        // A false from the default impl (Xbox pad / inert backend) is not an
        // error; cached above.
        ok = backend_.submitTouchpad(pad.serial, report);
        break;
    }
    rx_.exit();
    return ok;
}

bool SessionService::handlePointerData(uint32_t token, const TouchpadReport& report) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    bool ok = false;
    if (stable && slotToken == token && hotSessionMouse(session) &&
        hotSessionInputInteractive(session) && isMouseControlAllowed()) {
        PointerFrame frame;
        frame.sessionScoped = true;
        frame.stamp = keyEpoch;
        frame.slot = index;
        frame.row = row;
        frame.displayKey = displayKey;
        frame.report = report;
        ok = pointer_.pushFrame(frame);
    }
    rx_.exit();
    return ok;
}

bool SessionService::handleKeyboardData(uint32_t token, const KeyboardReport& report) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    bool enqueue = false;
    bool releaseAll = false;
    if (stable && slotToken == token && hotSessionKeyboard(session) &&
        hotSessionInputInteractive(session) && isKeyboardControlAllowed()) {
        RxKeyboardState& kst = rxKeyboard_[static_cast<size_t>(index)];
        if (kst.keyEpoch != keyEpoch) {
            kst = RxKeyboardState{};
            kst.keyEpoch = keyEpoch;
        }
        bool duplicate = false;
        if (kst.seenSeq) {
            const auto diff = static_cast<int16_t>(report.seq - kst.maxSeq);
            if (diff == 0) {
                duplicate = true;
            } else if (diff > 0) {
                const auto shift = static_cast<uint32_t>(diff);
                kst.seqMask = (shift >= 64U) ? 1ULL : ((kst.seqMask << shift) | 1ULL);
                kst.maxSeq = report.seq;
            } else {
                const auto age = static_cast<uint32_t>(-diff);
                if (age >= 64U || ((kst.seqMask >> age) & 1ULL) != 0ULL) {
                    duplicate = true;
                } else {
                    kst.seqMask |= (1ULL << age);
                }
            }
        } else {
            kst.seenSeq = true;
            kst.maxSeq = report.seq;
            kst.seqMask = 1ULL;
        }
        if (!duplicate) {
            enqueue = true;
            releaseAll = (report.flags & KEYBOARD_FLAG_RELEASE_ALL) != 0U;
        }
    }
    rx_.exit();
    if (!enqueue) return false;
    PointerFrame frame;
    frame.kind = releaseAll ? PointerFrame::Kind::ReleaseAllKeys : PointerFrame::Kind::Keyboard;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.keyboard = report;
    return pointer_.pushFrame(frame);
}

bool SessionService::handleTextData(uint32_t token, const TextReport& report) {
    if (report.utf8Len == 0U || report.utf8Len > report.utf8.size()) return false;
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
    });
    bool enqueue = false;
    if (stable && slotToken == token && hotSessionKeyboard(session) &&
        hotSessionInputInteractive(session) && isKeyboardControlAllowed()) {
        RxKeyboardState& kst = rxKeyboard_[static_cast<size_t>(index)];
        if (kst.keyEpoch != keyEpoch) {
            kst = RxKeyboardState{};
            kst.keyEpoch = keyEpoch;
        }
        const bool isNew =
            !kst.seenTextSeq || static_cast<int16_t>(report.seq - kst.maxTextSeq) > 0;
        if (isNew) {
            kst.seenTextSeq = true;
            kst.maxTextSeq = report.seq;
            enqueue = true;
        }
    }
    rx_.exit();
    if (!enqueue) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::Text;
    frame.text = report;
    return pointer_.pushFrame(frame);
}

bool SessionService::handlePointerAbsData(uint32_t token, const PointerAbsReport& report) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    bool enqueue = false;
    PointerAbsReport outReport = report;
    if (stable && slotToken == token && hotSessionMouse(session) &&
        hotSessionInputInteractive(session) && isMouseControlAllowed()) {
        if ((outReport.flags & POINTER_ABS_FLAG_HAS_SCROLL) != 0U &&
            (outReport.wheelV != 0 || outReport.wheelH != 0)) {
            RxKeyboardState& kst = rxKeyboard_[static_cast<size_t>(index)];
            if (kst.keyEpoch != keyEpoch) {
                kst = RxKeyboardState{};
                kst.keyEpoch = keyEpoch;
            }
            const bool isNew =
                !kst.seenAbsScrollSeq || static_cast<int16_t>(report.seq - kst.maxAbsScrollSeq) > 0;
            if (isNew) {
                kst.seenAbsScrollSeq = true;
                kst.maxAbsScrollSeq = report.seq;
            } else {
                outReport.wheelV = 0;
                outReport.wheelH = 0;
            }
        }
        enqueue = true;
    }
    rx_.exit();
    if (!enqueue) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::AbsPointer;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.abs = outReport;
    return pointer_.pushFrame(frame);
}

bool SessionService::handlePointerRelData(uint32_t token, const PointerRelReport& report) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionMouse(session) &&
                         hotSessionInputInteractive(session) && isMouseControlAllowed();
    rx_.exit();
    if (!allowed) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::RawRel;
    frame.stamp = keyEpoch;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.sessionScoped = true;
    frame.rawRelative = true;
    frame.rawRel = report;
    return pointer_.pushFrame(frame);
}

bool SessionService::handleTouchData(uint32_t token, const TouchReport& report) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionMouse(session) &&
                         hotSessionInputInteractive(session) && isMouseControlAllowed();
    rx_.exit();
    if (!allowed) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::Touch;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.touch = report;
    return pointer_.pushFrame(frame);
}

bool SessionService::handlePenData(uint32_t token, const PenReport& report) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    uint32_t row = 0;
    uint32_t displayKey = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        row = slot.row.load(std::memory_order_relaxed);
        displayKey = slot.activeDisplayKey.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionMouse(session) &&
                         hotSessionInputInteractive(session) && isMouseControlAllowed();
    rx_.exit();
    if (!allowed) return false;
    PointerFrame frame;
    frame.kind = PointerFrame::Kind::Pen;
    frame.slot = index;
    frame.row = row;
    frame.displayKey = displayKey;
    frame.pen = report;
    return pointer_.pushFrame(frame);
}

bool SessionService::handleClipboardData(uint32_t token, const ClipboardMessage& msg) {
    if (!isClipboardSyncAllowed()) return false;
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionClipboard(session);
    rx_.exit();
    if (!allowed) return false;
    if (!pendingClipboard_->push(PendingClipboardEvent{token, msg})) return false;
    notifySessionWake();
    return true;
}

bool SessionService::handleSessionModeData(uint32_t token, const SessionModeMessage& msg) {
    rx_.enter();
    const int index = hot_.find(token);
    if (index < 0) {
        rx_.exit();
        return false;
    }
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t session = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
    });
    const bool allowed = stable && slotToken == token && hotSessionScreen(session);
    rx_.exit();
    if (!allowed) return false;
    if (!pendingSessionMode_.push(PendingSessionModeEvent{token, msg})) return false;
    notifySessionWake();
    return true;
}

uint32_t SessionService::takePointerStampLocked() {
    if (++nextPointerStamp_ == 0) ++nextPointerStamp_;
    return nextPointerStamp_;
}

void SessionService::releasePointerLocked(Controller& ctrl) {
    if (ctrl.serialNo == 0 || ctrl.serialNo > MAX_BACKEND_CONTROLLERS) return;
    ctrl.pointerStamp = takePointerStampLocked();
    PointerCommand release;
    release.kind = PointerCommand::Kind::Release;
    release.serial = ctrl.serialNo;
    release.stamp = ctrl.pointerStamp;
    pointer_.post(release);
}

void SessionService::releaseSessionPointerLocked(Connection& conn) {
    if (conn.slot < 0 || conn.hot == nullptr) return;
    PointerCommand release;
    release.kind = PointerCommand::Kind::ReleaseSession;
    release.slot = conn.slot;
    release.stamp = conn.hot->keyEpoch.load(std::memory_order_relaxed) + 1;
    pointer_.post(release);
}

void SessionService::releaseConnectionPointerLocked(Connection& conn) {
    releaseSessionPointerLocked(conn);
    for (auto& ctrl : conn.controllers) {
        if (ctrl.active) releasePointerLocked(ctrl);
    }
}

// A Test burst owns the surface until its hold ends: the cache takes the
// game's write, the tick gives it back (bench rule 3).
static bool testHolds(const Controller& ctrl, satellite::FeedbackLane lane) {
    return (ctrl.testHeldLanes & satellite::feedbackLaneBit(lane)) != 0;
}

void SessionService::handleLightbarFromBackend(uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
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
    if (!readAudioTarget(serial, target)) return;

    FeedbackHotState& fb = feedbackHot_[serial];
    if (fb.gen.load(std::memory_order_acquire) != target.gen) return;

    const int64_t atMs = wallClockMs();
    fb.lightbarAtMs.store(atMs, std::memory_order_relaxed);
    fb.lightbarCount.fetch_add(1, std::memory_order_relaxed);
    fb.lastGameOutput.store(static_cast<uint8_t>(GameOutputKind::Lightbar),
                            std::memory_order_relaxed);
    fb.lastGameOutputAtMs.store(atMs, std::memory_order_release);

    // Coalesce unchanged colours atomically (bit 24 = valid).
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
        const EndpointRead read = readAudioEndpoint(serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) { client_.sendLightbarEndpoint(to, ctrlIdx, r, g, b); }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void SessionService::handleTriggerEffectsFromBackend(uint32_t serial,
                                                     const TriggerEffectsReport& report) {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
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
    if (!readAudioTarget(serial, target)) return;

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
        const EndpointRead read = readAudioEndpoint(serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) {
            client_.sendTriggerEffectsEndpoint(to, ctrlIdx, report);
        }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void SessionService::handlePlayerLedsFromBackend(uint32_t serial, uint8_t ledMask) {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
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
    if (!readAudioTarget(serial, target)) return;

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
        const EndpointRead read = readAudioEndpoint(serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) { client_.sendPlayerLedsEndpoint(to, ctrlIdx, ledMask); }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

void SessionService::handleMicLedFromBackend(uint32_t serial, uint8_t state) {
    // Malformed state: the DS5 report byte only ever carries off/on/pulse, so
    // anything else is a decode bug or a hostile report. Drop rather than
    // forward a value the client would have to guess at.
    if (state >= MIC_LED_STATE_COUNT) return;
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    AudioTarget target;
    if (!readAudioTarget(serial, target)) return;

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
        const EndpointRead read = readAudioEndpoint(serial, target.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) { client_.sendMicLedEndpoint(to, ctrlIdx, state); }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

// The caches above hold what the game last set, sent or not (a slot without the
// cap still caches it), and an unchanged state is never sent twice: a client
// that relaunched and re-PUT would not see it again, nor one set before the
// session could be reached or while the slot lacked the cap. Rumble is a
// command with a lifetime that refreshes on its own, and the audio lanes are
// streams. The mic lamp also mutes the pad's microphone on a client, where the
// user's own mute writes the same lamp: a replay is no new write from the game,
// and would undo an unmute. None of those is replayed.
void SessionService::resendFeedbackStateLocked(const Connection& conn) {
    for (const auto& ctrl : conn.controllers) {
        if (ctrl.active) resendControllerFeedbackStateLocked(conn, ctrl);
    }
}

void SessionService::resendControllerFeedbackStateLocked(const Connection& conn,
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
    const bool resendLightbar = ctrl.lastLightbarValid && ctrl.lightbarCapable();
    if (resendLightbar) {
        client_.sendLightbar(conn, ctrl.index, ctrl.lightbarR, ctrl.lightbarG, ctrl.lightbarB);
    }
    const bool resendTriggerEffects = ctrl.lastTriggerEffectsValid && ctrl.triggerEffectsCapable();
    if (resendTriggerEffects) client_.sendTriggerEffects(conn, ctrl.index, ctrl.lastTriggerEffects);
    const bool resendPlayerLeds = ctrl.lastPlayerLedsValid && ctrl.playerLedsCapable();
    if (resendPlayerLeds) client_.sendPlayerLeds(conn, ctrl.index, ctrl.playerLeds);
}

bool SessionService::handleSpeakerAudioFromBackend(uint32_t serial, const int16_t* stereo48k,
                                                   size_t frames) {
    if (stereo48k == nullptr || frames == 0) return false;

    if (!audioPolicy().speaker) return false;

    AudioTarget target;
    if (!readAudioTarget(serial, target)) return false;

    // Emit only to senders that advertised CAP_SPEAKER; encoding for a client
    // that would drop the frame is pure wasted CPU.
    if ((target.caps & CAP_SPEAKER) == 0) return false;

    return encodeAndSendAudio(OutboundAudioLane::Speaker, serial, target, stereo48k, frames);
}

bool SessionService::handleHapticAudioFromBackend(uint32_t serial, const int16_t* stereo48k,
                                                  size_t frames) {
    if (stereo48k == nullptr || frames == 0) return false;

    if (!audioPolicy().haptics) return false;

    AudioTarget target;
    if (!readAudioTarget(serial, target)) return false;

    // The waveform to a sender that can play it; a reduction to whoever can
    // only rumble; nothing to a sender with neither. Never both: a client
    // playing the waveform is already rendering the effect, and a motor
    // shaking alongside its own voice coils would double it.
    if ((target.caps & CAP_HAPTIC_AUDIO) != 0) {
        return encodeAndSendAudio(OutboundAudioLane::Haptic, serial, target, stereo48k, frames);
    }
    if ((target.caps & CAP_RUMBLE) == 0) return false;

    // Re-window into whole 20 ms frames exactly as the encode path does, so
    // the reduction sees the same windows the waveform would have been cut
    // into. A partial tail waits for the rest of its frame in a fixed array.
    AudioLane& lane = audioLane(OutboundAudioLane::Haptic, serial, target.gen);
    const size_t frameSamples = static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_HAPTIC_CHANNELS;
    size_t consumed = 0;
    if (lane.pendingCount > 0) {
        const size_t need = frameSamples - lane.pendingCount;
        const size_t offered = frames * AUDIO_HAPTIC_CHANNELS;
        const size_t take = need < offered ? need : offered;
        std::memcpy(lane.pending.data() + lane.pendingCount, stereo48k, take * sizeof(int16_t));
        lane.pendingCount += take;
        consumed = take / AUDIO_HAPTIC_CHANNELS;
        if (lane.pendingCount < frameSamples) return true;
        reduceHapticWindow(serial, target.gen, lane.pending.data());
        lane.pendingCount = 0;
    }
    while (frames - consumed >= static_cast<size_t>(AUDIO_FRAME_SAMPLES)) {
        reduceHapticWindow(serial, target.gen, stereo48k + consumed * AUDIO_HAPTIC_CHANNELS);
        consumed += AUDIO_FRAME_SAMPLES;
    }
    if (consumed < frames) {
        const size_t tailSamples = (frames - consumed) * AUDIO_HAPTIC_CHANNELS;
        std::memcpy(lane.pending.data(), stereo48k + consumed * AUDIO_HAPTIC_CHANNELS,
                    tailSamples * sizeof(int16_t));
        lane.pendingCount = tailSamples;
    }
    return true;
}

void SessionService::reduceHapticWindow(uint32_t serial, uint32_t gen, const int16_t* frame) {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    const RumbleReport level =
        satellite::audio::hapticWindowToRumble(frame, static_cast<size_t>(AUDIO_FRAME_SAMPLES));
    const uint32_t packedLevel = packMotors(level);

    // 100% lock-free on AudioWorker: resolve endpoint under RxEpoch grace
    // bracket, atomically publish packed (level, expiry) in one 64-bit word,
    // and serialize mix + TX via wait-free drainRumbleTx.
    const size_t participant = rxAudioParticipant(serial, 1);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(serial, gen, to, ctrlIdx);
        if (read == EndpointRead::Bound) {
            RumbleHotState& st = rumbleHot_[serial];
            if (st.gen.load(std::memory_order_acquire) == gen) {
                bumpAudio(audio_.hapticReducedToRumble);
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
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

bool SessionService::handleMicAudio(uint32_t token, uint8_t ctrlIdx, uint16_t seq,
                                    const uint8_t* opus, size_t opusLen) {
    if (opus == nullptr || opusLen == 0) return false;

    const bool hostWantsMic = audioPolicy().mic;

    rx_.enter();
    PadRead pad;
    // No session: nothing to log against, and an unroutable token is exactly
    // what a stale or spoofed datagram looks like.
    if (!readPad(token, ctrlIdx, pad)) {
        rx_.exit();
        return false;
    }

    uint8_t cause = 0;
    if (!pad.active) {
        cause = MIC_DROP_LOG_NO_CONTROLLER;
    } else if ((hotPadCaps(pad.info) & CAP_MIC) == 0) {
        // Caps advertise the client's own source: a sender that never claimed a
        // microphone has no business streaming one, so this is a gate and not a
        // best-effort hint (unlike MSG_MOTION, which is accepted uncapped).
        cause = MIC_DROP_LOG_NO_CAP;
    } else if (!hostWantsMic) {
        // Host-side off switch. Checked after the cap so a misconfigured client
        // still gets told about its own mistake first, and before the rate-limit
        // window so a disabled direction does not quietly consume budget.
        cause = MIC_DROP_LOG_HOST_DISABLED;
    } else {
        // Fixed one-second window: cheap, and the stream is a steady 50 packets/s
        // so there is no burst shape worth a token bucket. A client running hot
        // loses the overflow, not the session.
        RxPad& rx = rxPadFor(pad);
        const auto now = std::chrono::steady_clock::now();
        if (rx.micPacketsInWindow == 0 ||
            now - hotTime(rx.micWindowStart) >= std::chrono::seconds(1)) {
            rx.micWindowStart = hotTicks(now);
            rx.micPacketsInWindow = 0;
        }
        if (rx.micPacketsInWindow >= MIC_AUDIO_MAX_PACKETS_PER_SEC) {
            cause = MIC_DROP_LOG_RATE_LIMIT;
        } else {
            rx.micPacketsInWindow++;
        }
    }
    rx_.exit();

    if (cause != 0) return dropMicFrame(pad, ctrlIdx, cause);
    return handOverMicFrame(pad, ctrlIdx, seq, opus, opusLen);
}

bool SessionService::dropMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint8_t cause) {
    bumpAudio(audio_.micDropped);
    RxSession& session = rxSessions_[static_cast<size_t>(pad.slot)];
    if (session.keyEpoch != pad.keyEpoch) {
        session.keyEpoch = pad.keyEpoch;
        session.micDropLogged = 0;
    }
    if ((session.micDropLogged & cause) != 0) return false;
    std::string name;
    if (!sessionName(pad.slot, pad.keyEpoch, name)) return false;
    session.micDropLogged |= cause;
    std::string why;
    if (cause == MIC_DROP_LOG_NO_CONTROLLER) {
        why = "no such bound controller";
    } else if (cause == MIC_DROP_LOG_NO_CAP) {
        why = "sender never advertised the mic cap";
    } else if (cause == MIC_DROP_LOG_HOST_DISABLED) {
        why = "controller microphone is off on the host";
    } else {
        why = "more than " + std::to_string(MIC_AUDIO_MAX_PACKETS_PER_SEC) + " packets/s";
    }
    log_.logMsg(LogLevel::WARN, "service",
                "Mic audio from " + name + " controller #" + std::to_string(ctrlIdx) +
                    " dropped: " + why);
    return false;
}

bool SessionService::handOverMicFrame(const PadRead& pad, uint8_t ctrlIdx, uint16_t seq,
                                      const uint8_t* opus, size_t opusLen) {
    if (opusLen > MIC_PACKET_MAX_BYTES) {
        mic_.noteRejected();
        return false;
    }
    MicPacket* packet = mic_.claim();
    if (packet == nullptr) {
        bumpAudio(audio_.micDropped);
        return false;
    }
    packet->serial = pad.serial;
    packet->gen = pad.gen;
    packet->slot = pad.slot;
    packet->ctrlIdx = ctrlIdx;
    packet->keyEpoch = pad.keyEpoch;
    packet->seq = seq;
    packet->length = static_cast<uint16_t>(opusLen);
    std::memcpy(packet->bytes, opus, opusLen);
    mic_.publish();
    return true;
}

SessionService::AudioLane& SessionService::audioLane(OutboundAudioLane lane, uint32_t serial,
                                                     uint32_t gen) {
    const bool speaker = lane == OutboundAudioLane::Speaker;
    AudioLane& state = speaker ? speakerLanes_[serial] : hapticLanes_[serial];
    if (state.gen == gen) return state;
    state.gen = gen;
    auto& staged = speaker ? stagedSpeakerEnc_[serial] : stagedHapticEnc_[serial];
    state.encoder.reset(staged.exchange(nullptr, std::memory_order_acq_rel));
    state.pendingCount = 0;
    state.seq = 0;
    return state;
}

bool SessionService::readAudioTarget(uint32_t serial, AudioTarget& out) const {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        const uint32_t owner = hot_.padOwners[serial].load(std::memory_order_acquire);
        const int slot = hotOwnerSlot(owner);
        const uint8_t ctrlIdx = hotOwnerIndex(owner);
        if (slot < 0 || slot >= MAX_SESSIONS || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return false;
        const HotSlot& hot = hot_.slots[static_cast<size_t>(slot)];
        uint32_t word = 0;
        uint32_t info = 0;
        uint32_t gen = 0;
        const bool stable = hot.read([&] {
            word = hot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
            info = hot.padInfo[ctrlIdx].load(std::memory_order_relaxed);
            gen = hot.padGen[ctrlIdx].load(std::memory_order_relaxed);
        });
        if (!stable) {
            std::this_thread::yield();
            continue;
        }
        if ((word & HOT_CTRL_ACTIVE) == 0 || (word & HOT_CTRL_SERIAL_MASK) != serial) return false;
        out.gen = gen;
        out.caps = hotPadCaps(info);
        return true;
    }
    return false;
}

SessionService::EndpointRead SessionService::readAudioEndpoint(uint32_t serial, uint32_t gen,
                                                               SessionEndpoint& to,
                                                               uint8_t& ctrlIdx) {
    const uint32_t owner = hot_.padOwners[serial].load(std::memory_order_acquire);
    const int slot = hotOwnerSlot(owner);
    ctrlIdx = hotOwnerIndex(owner);
    if (slot < 0 || slot >= MAX_SESSIONS || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) {
        return EndpointRead::Unbound;
    }
    HotSlot& hot = hot_.slots[static_cast<size_t>(slot)];
    uint32_t token = 0;
    uint32_t word = 0;
    uint32_t padGen = 0;
    const bool stable = hot.read([&] {
        token = hot.token.load(std::memory_order_relaxed);
        word = hot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
        padGen = hot.padGen[ctrlIdx].load(std::memory_order_relaxed);
        hot.loadKey(to.key);
    });
    if (!stable) return EndpointRead::Changing;
    const bool bound = token != 0 && (word & HOT_CTRL_ACTIVE) != 0 &&
                       (word & HOT_CTRL_SERIAL_MASK) == serial && padGen == gen;
    if (!bound) return EndpointRead::Unbound;
    to.token = token;
    to.slot = &hot;
    return EndpointRead::Bound;
}

void SessionService::sendAudioWindow(OutboundAudioLane lane, uint32_t serial, AudioLane& state,
                                     const int16_t* frame) {
    const bool speaker = lane == OutboundAudioLane::Speaker;
    const int channels = speaker ? AUDIO_SPEAKER_CHANNELS : AUDIO_HAPTIC_CHANNELS;

    // Suppressed frames do NOT advance seq, unlike the encode failure below.
    // A failed encode lost real audio and the client should conceal a hole;
    // digital silence lost nothing, and its correct rendering is the silence a
    // starved sink already plays. Advancing here would instead ask the client
    // to run PLC over a gap that has no signal to guess at, and Opus would
    // invent noise where the game wrote none. Skipping also leaves the encoder
    // and the decoder resting on the same last real frame, so neither drifts.
    // For haptics this is also the steady state: a pad's actuators are silent
    // far more than a speaker is, so the lane costs nothing until a game
    // actually plays an effect.
    if (isDigitalSilence(frame, static_cast<size_t>(AUDIO_FRAME_SAMPLES) *
                                    static_cast<size_t>(channels))) {
        bumpAudio(speaker ? audio_.speakerSilenceSuppressed : audio_.hapticSilenceSuppressed);
        return;
    }

    uint8_t packet[MAX_INNER_PAYLOAD_BYTES - AUDIO_WIRE_HEADER_BYTES];
    const size_t bytes = state.encoder->encode(frame, AUDIO_FRAME_SAMPLES, packet, sizeof(packet));
    // The seq advances even when the encode failed. The 20 ms happened; saying
    // so lets the client conceal a hole instead of silently playing the stream
    // short and drifting against the game's clock.
    const uint16_t seq = state.seq++;
    if (bytes == 0) {
        bumpAudio(speaker ? audio_.speakerEncodeFailed : audio_.hapticEncodeFailed);
        return;
    }
    const size_t participant = rxAudioParticipant(serial, speaker ? 0 : 1);
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        rx_.enter(participant);
        SessionEndpoint to;
        uint8_t ctrlIdx = 0;
        const EndpointRead read = readAudioEndpoint(serial, state.gen, to, ctrlIdx);
        if (read == EndpointRead::Bound && speaker) {
            bumpAudio(audio_.speakerSent);
            client_.sendSpeakerAudio(to, ctrlIdx, seq, packet, bytes);
        } else if (read == EndpointRead::Bound) {
            bumpAudio(audio_.hapticSent);
            client_.sendHapticAudio(to, ctrlIdx, seq, packet, bytes);
        }
        rx_.exit(participant);
        if (read != EndpointRead::Changing) return;
        std::this_thread::yield();
    }
}

bool SessionService::encodeAndSendAudio(OutboundAudioLane lane, uint32_t serial,
                                        const AudioTarget& target, const int16_t* stereo48k,
                                        size_t frames) {
    const bool speaker = lane == OutboundAudioLane::Speaker;
    const int channels = speaker ? AUDIO_SPEAKER_CHANNELS : AUDIO_HAPTIC_CHANNELS;
    AudioLane& state = audioLane(lane, serial, target.gen);
    if (!state.encoder) {
        auto& staged = speaker ? stagedSpeakerEnc_[serial] : stagedHapticEnc_[serial];
        state.encoder.reset(staged.exchange(nullptr, std::memory_order_acq_rel));
    }
    if (!state.encoder && audioCodecs_ != nullptr) {
        state.encoder =
            speaker ? audioCodecs_->makeSpeakerEncoder() : audioCodecs_->makeHapticEncoder();
    }
    // No codec: accepted and dropped, same as the inbound direction.
    if (!state.encoder) return true;

    const size_t frameSamples = static_cast<size_t>(AUDIO_FRAME_SAMPLES) * channels;
    size_t consumed = 0; // frames taken from stereo48k

    // A backend hands over whatever its ring held, which is a batch boundary,
    // not a codec boundary: half a window, three windows, anything. Top up the
    // leftover tail first in the fixed pending buffer so frames stay contiguous
    // across calls without touching the heap.
    if (state.pendingCount > 0) {
        const size_t need = frameSamples - state.pendingCount;
        const size_t offered = frames * channels;
        const size_t take = need < offered ? need : offered;
        std::memcpy(state.pending.data() + state.pendingCount, stereo48k, take * sizeof(int16_t));
        state.pendingCount += take;
        consumed = take / channels;
        if (state.pendingCount < frameSamples) return true; // still short of a window
        sendAudioWindow(lane, serial, state, state.pending.data());
        state.pendingCount = 0;
    }

    // Whole windows go straight from the caller's buffer; the steady state
    // (exactly one window per call) never copies.
    while (frames - consumed >= static_cast<size_t>(AUDIO_FRAME_SAMPLES)) {
        sendAudioWindow(lane, serial, state, stereo48k + consumed * channels);
        consumed += AUDIO_FRAME_SAMPLES;
    }
    if (consumed < frames) {
        const size_t tailSamples = (frames - consumed) * channels;
        std::memcpy(state.pending.data(), stereo48k + consumed * channels,
                    tailSamples * sizeof(int16_t));
        state.pendingCount = tailSamples;
    }
    return true;
}

bool SessionService::handleBatteryUpdate(uint32_t token, uint8_t ctrlIdx,
                                         const BatteryReport& report) {
    // 0xFF is the documented "unknown" sentinel; 101..254 is malformed.
    if (report.level != BATTERY_LEVEL_UNKNOWN && report.level > 100) return false;
    if (report.status >= BATTERY_STATUS_COUNT) return false;

    rx_.enter();
    PadRead pad;
    const bool accepted = readPad(token, ctrlIdx, pad) && pad.active;
    if (accepted) {
        backend_.submitBattery(pad.serial, report); // no-op on backends without a battery surface
        noteRxWrite();
        publishRxBattery(rxPadFor(pad), report);
    }
    rx_.exit();
    return accepted;
}

bool SessionService::getDecryptInfo(uint32_t token, CryptoKey& outKey, uint32_t& outLastCounter,
                                    bool* outSeenCounter, int* outSlot) const {
    const int index = hot_.find(token);
    if (index < 0) return false;
    const HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        slot.loadKey(outKey.data());
    });
    if (!stable || slotToken != token) return false;
    const bool seen = slot.replayKeyEpoch.load(std::memory_order_relaxed) == keyEpoch;
    outLastCounter = seen ? slot.lastCounter.load(std::memory_order_relaxed) : 0;
    if (outSeenCounter != nullptr) *outSeenCounter = seen;
    if (outSlot != nullptr) *outSlot = index;
    return true;
}

void SessionService::recordHotDatagram(uint32_t token, uint32_t counter, uint64_t clientAddr,
                                       int slotHint, std::chrono::steady_clock::time_point now) {
    const int index =
        (slotHint >= 0 && slotHint < static_cast<int>(MAX_SESSIONS) &&
         hot_.tokens[static_cast<size_t>(slotHint)].load(std::memory_order_relaxed) == token)
            ? slotHint
            : hot_.find(token);
    if (index < 0) return;
    HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
    });
    if (stable && slotToken == token) recordDatagram(slot, keyEpoch, counter, clientAddr, now);
}

bool SessionService::submitHotFrame(uint32_t token, uint8_t ctrlIdx, const InputReport& input,
                                    bool record, uint32_t counter, uint64_t clientAddr,
                                    int slotHint, std::chrono::steady_clock::time_point now) {
    const int index =
        (slotHint >= 0 && slotHint < static_cast<int>(MAX_SESSIONS) &&
         hot_.tokens[static_cast<size_t>(slotHint)].load(std::memory_order_relaxed) == token)
            ? slotHint
            : hot_.find(token);
    if (index < 0) return false;
    HotSlot& slot = hot_.slots[static_cast<size_t>(index)];
    const bool knownIdx = ctrlIdx < MAX_CONTROLLERS_PER_CONN;
    uint32_t slotToken = 0;
    uint32_t keyEpoch = 0;
    uint32_t session = 0;
    uint32_t word = 0;
    const bool stable = slot.read([&] {
        slotToken = slot.token.load(std::memory_order_relaxed);
        keyEpoch = slot.keyEpoch.load(std::memory_order_relaxed);
        session = slot.session.load(std::memory_order_relaxed);
        if (knownIdx) word = slot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
    });
    if (!stable || slotToken != token) return false;
    if (record) recordDatagram(slot, keyEpoch, counter, clientAddr, now);
    if (!hotSessionInputGamepad(session)) return false;
    if ((word & HOT_CTRL_ACTIVE) == 0) return false;
    const uint32_t serial = word & HOT_CTRL_SERIAL_MASK;
    // The one hot-path addition of the diagnostics snapshot: a relaxed
    // increment by the counter's only writer.
    std::atomic<uint64_t>& frames = inputFrames_[serial];
    frames.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return backend_.submitInput(serial, input);
}

void SessionService::updatePostDecrypt(uint32_t token, uint32_t counter,
                                       const std::string& clientIP, uint16_t clientPort) {
    updatePostDecryptV4(token, counter, parseIPv4Nbo(clientIP), clientPort);
}

void SessionService::updatePostDecryptV4(uint32_t token, uint32_t counter,
                                         uint32_t ipv4NetworkOrder, uint16_t clientPort,
                                         int slotHint, std::chrono::steady_clock::time_point now) {
    rx_.enter();
    recordHotDatagram(token, counter, packClientAddr(ipv4NetworkOrder, clientPort), slotHint, now);
    rx_.exit();
}

bool SessionService::handleGamepadDataAndUpdate(uint32_t token, uint32_t counter,
                                                uint32_t ipv4NetworkOrder, uint16_t clientPort,
                                                uint8_t ctrlIdx, const InputReport& input,
                                                int slotHint,
                                                std::chrono::steady_clock::time_point now) {
    rx_.enter();
    const bool ok = submitHotFrame(token, ctrlIdx, input, true, counter,
                                   packClientAddr(ipv4NetworkOrder, clientPort), slotHint, now);
    rx_.exit();
    return ok;
}

SessionService::ConnectionSnapshot::CtrlInfo
SessionService::snapshotController(const Connection& conn, const Controller& ctrl) const {
    ConnectionSnapshot::CtrlInfo info{};
    info.index = ctrl.index;
    info.serial = ctrl.serialNo;
    info.active = true;
    info.pluggedIn = backend_.isDevicePlugged(ctrl.serialNo);
    info.hostDisabled = backend_.hostDisabled(ctrl.serialNo);
    info.controllerType = ctrl.controllerType;
    info.touchpadMode = ctrl.touchpadMode;
    info.batteryLevel = BATTERY_LEVEL_UNKNOWN;
    info.batteryStatus = BATTERY_STATUS_UNKNOWN;
    info.motionCapable = ctrl.motionCapable();
    info.motionSinkSupportedForType = backend_.supportsMotionForType(ctrl.controllerType);
    info.backendId = backend_.backendIdForSerial(ctrl.serialNo);
    info.motionBackendOk = backend_.motionBackendOk(ctrl.serialNo);
    info.lightbarCapable = ctrl.lightbarCapable();
    info.lightbarKnown = ctrl.lastLightbarValid;
    info.lightbarR = ctrl.lightbarR;
    info.lightbarG = ctrl.lightbarG;
    info.lightbarB = ctrl.lightbarB;
    info.caps = ctrl.caps;
    info.lastGameOutput = ctrl.lastGameOutput;
    info.lastGameOutputAtMs = ctrl.lastGameOutputAtMs;
    info.requestedType = ctrl.requestedType;
    info.composite = backend_.hasAudioPersona(ctrl.serialNo);
    info.pluggedAtMs = ctrl.pluggedAtMs;
    info.input = satellite::inputFacts(ctrl.input, inputCountFor(ctrl));
    info.output = ctrl.output;
    if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
        const FeedbackHotState& fb = feedbackHot_[ctrl.serialNo];
        if (fb.gen.load(std::memory_order_acquire) == ctrl.plugGen) {
            const uint32_t lb = fb.lightbarPacked.load(std::memory_order_acquire);
            if ((lb & 0x01000000U) != 0U) {
                info.lightbarKnown = true;
                info.lightbarR = static_cast<uint8_t>(lb >> 16U);
                info.lightbarG = static_cast<uint8_t>(lb >> 8U);
                info.lightbarB = static_cast<uint8_t>(lb);
                info.output.lightbarR = info.lightbarR;
                info.output.lightbarG = info.lightbarG;
                info.output.lightbarB = info.lightbarB;
            }
            const uint64_t rCnt = fb.rumbleCount.load(std::memory_order_relaxed);
            if (rCnt > 0) {
                const uint32_t rm = fb.rumbleMotors.load(std::memory_order_relaxed);
                info.output.rumble.count = rCnt;
                info.output.rumble.atMs = fb.rumbleAtMs.load(std::memory_order_relaxed);
                info.output.rumbleStrong = static_cast<uint16_t>(rm);
                info.output.rumbleWeak = static_cast<uint16_t>(rm >> 16U);
            }
            const uint64_t lbCnt = fb.lightbarCount.load(std::memory_order_relaxed);
            if (lbCnt > 0) {
                info.output.lightbar.count = lbCnt;
                info.output.lightbar.atMs = fb.lightbarAtMs.load(std::memory_order_relaxed);
            }
            const uint64_t trCnt = fb.triggerCount.load(std::memory_order_relaxed);
            if (trCnt > 0) {
                info.output.triggerEffects.count = trCnt;
                info.output.triggerEffects.atMs = fb.triggerAtMs.load(std::memory_order_relaxed);
                TriggerEffectsReport tr{};
                bool trValid = false;
                if (fb.readTriggers(tr, trValid) && trValid) info.output.triggers = tr;
            }
            const uint64_t plCnt = fb.playerLedsCount.load(std::memory_order_relaxed);
            if (plCnt > 0) {
                info.output.playerLeds.count = plCnt;
                info.output.playerLeds.atMs = fb.playerLedsAtMs.load(std::memory_order_relaxed);
                info.output.playerLedsMask =
                    static_cast<uint8_t>(fb.playerLedsPacked.load(std::memory_order_relaxed));
            }
            const uint64_t mlCnt = fb.micLedCount.load(std::memory_order_relaxed);
            if (mlCnt > 0) {
                info.output.micLed.count = mlCnt;
                info.output.micLed.atMs = fb.micLedAtMs.load(std::memory_order_relaxed);
                info.output.micLedState =
                    static_cast<uint8_t>(fb.micLedPacked.load(std::memory_order_relaxed));
            }
            const int64_t lastAt = fb.lastGameOutputAtMs.load(std::memory_order_acquire);
            if (lastAt > 0) {
                info.lastGameOutput =
                    static_cast<GameOutputKind>(fb.lastGameOutput.load(std::memory_order_relaxed));
                info.lastGameOutputAtMs = lastAt;
            }
        }
    }
    RxPadView rx;
    const bool known = ctrl.serialNo >= 1 &&
                       ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
                       readRxPad(rxPads_[ctrl.serialNo], rx) && rx.gen == ctrl.plugGen;
    if (!known) return info;
    info.motionActive = (rx.flags & RX_PAD_MOTION) != 0;
    info.motionSink = (rx.flags & RX_PAD_MOTION_SINK) != 0;
    if (info.motionActive) info.motion = rx.motion;
    info.batteryKnown = (rx.flags & RX_PAD_BATTERY) != 0;
    if (info.batteryKnown) {
        info.batteryLevel = rx.battery.level;
        info.batteryStatus = rx.battery.status;
    }
    const uint32_t keyEpoch = conn.hot->keyEpoch.load(std::memory_order_relaxed);
    info.touchpadActive = (rx.flags & RX_PAD_TOUCHPAD) != 0 &&
                          rx.touchpadMode == ctrl.touchpadMode && rx.touchpadKeyEpoch == keyEpoch;
    if (info.touchpadActive) info.touchpad = rx.touchpad;
    return info;
}

// The REST-open grace window counts as liveness so a fresh PUT doesn't flash
// "not responding".
DeviceLinkState SessionService::linkStateAt(const Connection& conn,
                                            std::chrono::steady_clock::time_point now) {
    const auto stallThreshold =
        std::chrono::seconds(HEARTBEAT_INTERVAL_SEC * HEARTBEAT_STALL_FACTOR);
    const bool inGrace = now < conn.graceUntil;
    const bool stalled = !inGrace && now - lastPacketAt(conn) > stallThreshold;
    return stalled ? DeviceLinkState::NotResponding : DeviceLinkState::Active;
}

SessionService::ConnectionSnapshot
SessionService::snapshotConnection(uint32_t token, const Connection& conn,
                                   std::chrono::steady_clock::time_point now) const {
    ConnectionSnapshot cs;
    cs.connectionId = conn.connectionId;
    cs.token = token;
    cs.deviceId = conn.deviceId;
    cs.deviceName = conn.deviceName;
    const uint64_t clientAddr = conn.hot->clientAddr.load(std::memory_order_acquire);
    cs.clientIP = clientAddr != 0 ? formatIPv4Nbo(clientAddrIPv4(clientAddr)) : conn.clientIP;
    cs.connectedAtEpoch =
        std::chrono::duration_cast<std::chrono::seconds>(conn.connectedAt.time_since_epoch())
            .count();
    cs.epoch = conn.epoch;
    cs.activeControllerCount = conn.activeControllerCount;
    cs.mouseControlGranted = conn.mouseControlGranted && isMouseControlAllowed();
    cs.screenGranted = conn.screen.granted;
    cs.protocolVersion = conn.protocolVersion;
    cs.linkState = linkStateAt(conn, now);
    for (const auto& ctrl : conn.controllers) {
        if (ctrl.active) cs.controllers.push_back(snapshotController(conn, ctrl));
    }
    return cs;
}

SessionService::ConnectionsSnapshot SessionService::getConnectionsSnapshot() const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    ConnectionsSnapshot snap;
    snap.totalControllers = externalActiveControllers_;
    snap.maxControllers = MAX_BACKEND_CONTROLLERS;
    snap.backendAvailable = backend_.isBusOpen();
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [tok, conn] : connections_) {
        ConnectionSnapshot cs = snapshotConnection(tok, conn, now);
        snap.totalControllers += static_cast<int>(cs.controllers.size());
        snap.connections.push_back(std::move(cs));
    }
    return snap;
}

bool SessionService::isDeviceConnected(const std::string& deviceId) const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    for (auto& [tok, c] : connections_) {
        if (c.deviceId == deviceId) return true;
    }
    return false;
}

DeviceLinkState SessionService::linkStateForDevice(const std::string& deviceId) const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    for (auto& [tok, c] : connections_) {
        if (c.deviceId == deviceId) return linkStateAt(c, now);
    }
    return DeviceLinkState::Paired;
}

int SessionService::reapTimedOut() {
    int reaped = 0;
    std::vector<std::string> reapedDevices;
    std::vector<EndedSession> ended;
    {
        std::unique_lock<TrackedMutex> topo(topoMtx_, std::try_to_lock);
        if (!topo.owns_lock()) return 0;
        std::vector<RetiredSerial> retired;
        std::unique_lock<TrackedMutex> lk(mtx_);
        auto now = std::chrono::steady_clock::now();
        auto timeout = std::chrono::seconds(HEARTBEAT_INTERVAL_SEC * HEARTBEAT_MISS_MAX);

        for (auto it = connections_.begin(); it != connections_.end();) {
            Connection& conn = it->second;
            const auto lastPacket = lastPacketAt(conn);
            const auto silentFor =
                std::chrono::duration_cast<std::chrono::seconds>(now - lastPacket);
            // The REST upsert counts as provisional liveness until graceUntil, so a
            // half-open session (UDP blocked) surfaces client-side instead of
            // flapping through here.
            if (now - lastPacket > timeout && now > conn.graceUntil) {
                log_.logMsg(LogLevel::INFO, "service",
                            "Reaper: timed out connection for " + connectionLabel(conn) +
                                " after " + std::to_string(silentFor.count()) +
                                " s without a packet");
                reapedDevices.push_back(conn.deviceId);
                retireConnectionLocked(conn, retired);
                it = connections_.erase(it);
                reaped++;
                continue;
            }
            if (linkStateAt(conn, now) == DeviceLinkState::NotResponding) {
                if (!conn.stallLogged) {
                    conn.stallLogged = true;
                    const auto reapIn = timeout - silentFor;
                    log_.logMsg(LogLevel::WARN, "service",
                                "Link to " + connectionLabel(conn) +
                                    " has gone silent: no packet for " +
                                    std::to_string(silentFor.count()) + " s (reaper in " +
                                    std::to_string(reapIn.count()) + " s)");
                }
            } else {
                conn.stallLogged = false;
            }
            ++it;
        }
        if (reaped > 0) {
            activeSessions_.store(static_cast<int>(connections_.size()), std::memory_order_seq_cst);
            ended = endedSessionsLocked(reapedDevices);
        }
        lk.unlock();
        if (reaped > 0) finishTeardown(retired);
    }
    tellSessionsEnded(ended, SessionEnding::TimedOut);
    if (reaped > 0) notifyActivePads();
    return reaped;
}

bool SessionService::isBackendAvailable() const { return backend_.isBusOpen(); }

int64_t SessionService::uptimeSeconds() const {
    const auto elapsed = std::chrono::steady_clock::now() - startedAt_;
    return std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
}

int SessionService::activeSessionCount() const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    return static_cast<int>(connections_.size());
}

AudioStreamCounts SessionService::audioCounts() const {
    AudioStreamCounts c;
    const MicCounts mic = mic_.counts();
    c.micAccepted = mic.accepted;
    c.micDropped = audio_.micDropped.load(std::memory_order_relaxed);
    c.micLate = mic.late;
    c.micDecoded = mic.decoded;
    c.micFecRecovered = mic.fecRecovered;
    c.micConcealed = mic.concealed;
    c.speakerSent = audio_.speakerSent.load(std::memory_order_relaxed);
    c.speakerSilenceSuppressed = audio_.speakerSilenceSuppressed.load(std::memory_order_relaxed);
    c.speakerEncodeFailed = audio_.speakerEncodeFailed.load(std::memory_order_relaxed);
    c.hapticSent = audio_.hapticSent.load(std::memory_order_relaxed);
    c.hapticSilenceSuppressed = audio_.hapticSilenceSuppressed.load(std::memory_order_relaxed);
    c.hapticEncodeFailed = audio_.hapticEncodeFailed.load(std::memory_order_relaxed);
    c.hapticReducedToRumble = audio_.hapticReducedToRumble.load(std::memory_order_relaxed);
    return c;
}

PointerCounts SessionService::pointerCounts() const { return pointer_.counts(); }

#ifdef SATELLITE_BUILD_TESTS
void SessionService::backdateForTest(uint32_t token, int lastPacketSecondsAgo,
                                     int graceSecondsAgo) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end()) return;
    const auto now = std::chrono::steady_clock::now();
    it->second.hot->lastPacketTicks.store(
        hotTicks(now - std::chrono::seconds(lastPacketSecondsAgo)), std::memory_order_relaxed);
    it->second.graceUntil = now - std::chrono::seconds(graceSecondsAgo);
}

void SessionService::resetMicRateWindowForTest(uint32_t token, uint8_t ctrlIdx) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end() || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return;
    const Controller& ctrl = it->second.controllers[ctrlIdx];
    if (!ctrl.active) return;
    RxPad& rx = rxPads_[ctrl.serialNo];
    if (rx.ownGen != ctrl.plugGen) return;
    // Exactly what handleMicAudio's window lapse does, without the second.
    rx.micWindowStart = 0;
    rx.micPacketsInWindow = 0;
}

void SessionService::endFeedbackTestHoldForTest(uint32_t token, uint8_t ctrlIdx) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end() || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return;
    it->second.controllers[ctrlIdx].testHoldEndsAt = std::chrono::steady_clock::now();
}

void SessionService::setSpeakerSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end() || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return;
    const Controller& ctrl = it->second.controllers[ctrlIdx];
    if (!ctrl.active) return;
    audioLane(OutboundAudioLane::Speaker, ctrl.serialNo, ctrl.plugGen).seq = seq;
}

void SessionService::setHapticSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end() || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return;
    const Controller& ctrl = it->second.controllers[ctrlIdx];
    if (!ctrl.active) return;
    audioLane(OutboundAudioLane::Haptic, ctrl.serialNo, ctrl.plugGen).seq = seq;
}

void SessionService::backdatePointerRefusalLogForTest(uint32_t token, int secondsAgo) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end()) return;
    PointerCommand backdate;
    backdate.kind = PointerCommand::Kind::BackdateRefusalLog;
    backdate.slot = it->second.slot;
    backdate.row = it->second.row;
    backdate.seconds = secondsAgo;
    pointer_.post(backdate);
}

void SessionService::backdatePointerRefusalNotifyForTest(uint32_t token, int secondsAgo) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end()) return;
    PointerCommand backdate;
    backdate.kind = PointerCommand::Kind::BackdateRefusalNotify;
    backdate.slot = it->second.slot;
    backdate.row = it->second.row;
    backdate.seconds = secondsAgo;
    pointer_.post(backdate);
}

SessionService::HeartbeatAckView SessionService::coldHeartbeatAckForTest(uint32_t token) const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    HeartbeatAckView view;
    auto it = connections_.find(token);
    if (it == connections_.end()) return view;
    view.found = true;
    view.backendAvailable = backend_.isBusOpen();
    view.totalActiveControllers = static_cast<uint8_t>(countGlobalActiveControllers());
    view.epoch = it->second.epoch;
    view.activeBitmap = activeBitmapLocked(it->second);
    return view;
}

bool SessionService::drainPointerForTest() { return pointer_.drainForTest(); }

bool SessionService::drainMicForTest() { return mic_.drainForTest(); }

std::thread::id SessionService::micThreadForTest() const { return mic_.threadIdForTest(); }

std::thread::id SessionService::pointerThreadForTest() const { return pointer_.threadIdForTest(); }

void SessionService::bindReceiveThreadForTest() {
    rxOwnerForTest_.store(std::this_thread::get_id(), std::memory_order_relaxed);
}

uint64_t SessionService::foreignRxWritesForTest() const {
    return foreignRxWrites_.load(std::memory_order_relaxed);
}
#endif

int SessionService::totalActiveControllers() const {
    return activePads_.load(std::memory_order_relaxed);
}

int SessionService::availableSlots() const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    int slots = 0;
    for (size_t i = 0; i < MAX_BACKEND_CONTROLLERS; i++) {
        if (!serialInUse_[i] && !serialQuarantined_[i]) slots++;
    }
    return slots;
}

int64_t SessionService::noteGameOutputLocked(Controller& ctrl, GameOutputKind kind) {
    const int64_t atMs = wallClockMs();
    ctrl.lastGameOutput = kind;
    ctrl.lastGameOutputAtMs = atMs;
    return atMs;
}

void SessionService::sampleInputActivity(int64_t nowMs) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    for (auto& [token, conn] : connections_) {
        for (Controller& ctrl : conn.controllers) {
            if (!ctrl.active) continue;
            const uint64_t count = inputCountFor(ctrl);
            satellite::sampleInputActivity(ctrl.input, count, nowMs);
        }
    }
}

uint64_t SessionService::inputCountFor(const Controller& ctrl) const {
    return inputFrames_[ctrl.serialNo & HOT_CTRL_SERIAL_MASK].load(std::memory_order_relaxed);
}

// Straight to the client port: the controller's caches keep what the game
// last wrote, so a later game write is judged against the game's own state
// and the give-back has the game's value to send.
void SessionService::sendTestLaneLocked(const Connection& conn, const Controller& ctrl,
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

// What the client shows once a test lets go: the game's last value, or off
// for a surface the game never set (bench rule 2).
void SessionService::giveBackTestLaneLocked(const Connection& conn, const Controller& ctrl,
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

void SessionService::giveBackTestHoldLocked(const Connection& conn, Controller& ctrl) {
    for (const satellite::FeedbackLaneInfo& info : satellite::FEEDBACK_LANES) {
        if (testHolds(ctrl, info.lane)) giveBackTestLaneLocked(conn, ctrl, info.lane);
    }
    ctrl.testHeldLanes = 0;
    if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
        feedbackHot_[ctrl.serialNo].gen.load(std::memory_order_acquire) == ctrl.plugGen) {
        feedbackHot_[ctrl.serialNo].testHeldLanes.store(0, std::memory_order_release);
    }
}

bool SessionService::testController(const std::string& connectionId, uint8_t ctrlIdx,
                                    const std::vector<satellite::FeedbackLane>& lanes,
                                    satellite::FeedbackTestPlan& outPlan) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    Connection* conn = findByConnectionId(connectionId);
    const bool inRange = ctrlIdx < MAX_CONTROLLERS_PER_CONN;
    if (conn == nullptr || !inRange || !conn->controllers[ctrlIdx].active) return false;
    Controller& ctrl = conn->controllers[ctrlIdx];
    outPlan = satellite::planFeedbackTest(ctrl.caps, lanes);
    for (const satellite::FeedbackLane lane : outPlan.sent) sendTestLaneLocked(*conn, ctrl, lane);
    const uint8_t held = satellite::heldFeedbackLanes(outPlan.sent);
    if (held != 0) {
        ctrl.testHeldLanes |= held;
        ctrl.testHoldEndsAt =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(satellite::TEST_HOLD_MS);
        if (ctrl.serialNo >= 1 && ctrl.serialNo <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS) &&
            feedbackHot_[ctrl.serialNo].gen.load(std::memory_order_acquire) == ctrl.plugGen) {
            feedbackHot_[ctrl.serialNo].testHeldLanes.store(ctrl.testHeldLanes,
                                                            std::memory_order_release);
        }
    }
    log_.logMsg(LogLevel::INFO, "service",
                "Test burst to controller #" + std::to_string(ctrlIdx) + " of " +
                    connectionLabel(*conn) + ": " + std::to_string(outPlan.sent.size()) +
                    " sent, " + std::to_string(outPlan.skipped.size()) + " skipped");
    return true;
}

uint32_t SessionService::allocateExternalController(GamepadIdentity identity,
                                                    const ExternalGamepadFeedback* feedback) {
    uint32_t serial = 0;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        releaseSettledSerials();
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            serial = allocateSerial();
        }
        if (serial == 0) return 0;

        bool plugged = false;
        {
            blockingRegion("backend.lifecycle");
            if (backend_.ensureBusOpen()) {
                externalFeedback_[serial].store(feedback, std::memory_order_release);
                plugged = backend_.pluginDevice(serial, identity);
                if (!plugged) {
                    externalFeedback_[serial].store(nullptr, std::memory_order_release);
                }
            }
        }
        if (!plugged) {
            bool idle = false;
            {
                std::lock_guard<TrackedMutex> lk(mtx_);
                releaseSerial(serial);
                idle = busIdleLocked();
            }
            closeBusIfIdle(idle);
            return 0;
        }
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            externalSerial_[serial - 1] = true;
            externalActiveControllers_++;
            activePads_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    notifyActivePads();
    return serial;
}

void SessionService::releaseExternalController(uint32_t serial) {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            if (!externalSerial_[serial - 1]) return;
            externalSerial_[serial - 1] = false;
            externalActiveControllers_--;
            activePads_.fetch_sub(1, std::memory_order_relaxed);
        }
        externalFeedback_[serial].store(nullptr, std::memory_order_seq_cst);
        while (externalFeedbackInFlight_[serial].load(std::memory_order_seq_cst) != 0U) {
            std::this_thread::yield();
        }
        std::vector<RetiredSerial> retired;
        retired.push_back(RetiredSerial{serial, false, backend_.backendIdForSerial(serial)});
        finishTeardown(retired);
    }
    notifyActivePads();
}
