// SPDX-License-Identifier: LGPL-3.0-or-later

// SessionService facade: policy configuration, screen-grant coordination,
// public session CRUD, external virtual controllers, and zero-overhead
// delegation to hot-path collaborators.
#include "session_service.h"

#include "core/session/hot_publish.h"
#include "ipv4_util.h"

#include <algorithm>
#include <cstring>

using satellite::parseIPv4Nbo;
namespace sess = satellite::session;

namespace {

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

SessionEnding endingFor(uint8_t closeReason) noexcept {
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

} // namespace

SessionService::SessionService(IGamepadPort& backend, IClientPort& client, ILogPort& log,
                               KeyDeriver keyDeriver, IAudioCodecFactory* audioCodecs,
                               ProcessBarrierFn processBarrier)
    : backend_(backend), client_(client), log_(log), keyDeriver_(std::move(keyDeriver)),
      audioCodecs_(audioCodecs), rx_(processBarrier) {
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
    backend_.setSpeakerAudioCallback([this](uint32_t serial, const int16_t* pcm, size_t frames) {
        handleSpeakerAudioFromBackend(serial, pcm, frames);
    });
    backend_.setHapticAudioCallback([this](uint32_t serial, const int16_t* pcm, size_t frames) {
        handleHapticAudioFromBackend(serial, pcm, frames);
    });
    backend_.setMicLedCallback(
        [this](uint32_t serial, uint8_t state) { handleMicLedFromBackend(serial, state); });
}

SessionService::~SessionService() = default;

// ---- Policy & Host Configuration ----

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

ControllerAudioPolicy SessionService::audioPolicy() const noexcept {
    return unpackAudioPolicy(audioPolicyBits_.load(std::memory_order_acquire));
}

void SessionService::setMousePolicy(MousePolicyFn fn) {
    mousePolicy_.store(fn, std::memory_order_release);
    notifyMousePolicyChanged();
}

void SessionService::setAllowMouseControl(bool allow) {
    allowMouseControl_.store(allow, std::memory_order_release);
    notifyMousePolicyChanged();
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
            sess::ConnectionWrite write(conn, rx_, hot_);
            conn.hot->session.store(sess::sessionWord(conn), std::memory_order_relaxed);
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
        (void)token;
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
        (void)token;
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
    hotInput_.drainDeferredEvents(
        [this](uint32_t token, const ClipboardMessage& msg) {
            ClipboardCallback cb;
            {
                std::lock_guard<TrackedMutex> lk(notifyMtx_);
                cb = clipboardCb_;
            }
            if (cb) cb(token, msg);
        },
        [this](uint32_t token, const SessionModeMessage& msg) {
            SessionModeCallback cb;
            {
                std::lock_guard<TrackedMutex> lk(notifyMtx_);
                cb = sessionModeCb_;
            }
            if (cb) cb(token, msg);
        });
}

void SessionService::notifySessionWake() {
    if (sessionWakeCb_) sessionWakeCb_();
}

void SessionService::notifyBackendFailure() {
    if (backendFailureCb_) backendFailureCb_();
}

// ---- Public Session & Controller CRUD ----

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
        const std::vector<ControllerDescriptor> desired = sess::dedupDescriptors(descriptors);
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
            const auto onAlloc = [this](uint32_t s) { feedback_.clearHidMotors(s); };
            sess::planSessionPads(conn != nullptr ? *conn : mint.row, desired, backend_, serials_,
                                  onAlloc, change);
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
            conn->mouseControlRequested = requestMouseControl;
            conn->mouseControlGranted =
                requestMouseControl && backend_.supportsRelativeMouse() && isMouseControlAllowed();
            conn->keyboardControlRequested =
                requestKeyboardControl && protocolVersion >= PROTOCOL_VERSION_V7;
            conn->keyboardControlGranted = conn->keyboardControlRequested &&
                                           backend_.supportsKeyboard() &&
                                           isKeyboardControlAllowed();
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
                res.controllers.push_back(sess::buildApplyResult(*conn, pad, backend_));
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
            const auto onAlloc = [this](uint32_t s) { feedback_.clearHidMotors(s); };
            sess::planPad(*conn, desc, backend_, serials_, onAlloc, change.pads.back());
            sess::deferUnservedAdds(change);
        }
        convergePads(*conn, change);
        bool idle = false;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            outResult = sess::buildApplyResult(*conn, change.pads.front(), backend_);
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
            if (present) change.pads.push_back(sess::planRemoval(ctrlIdx));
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
                        "Connection closed for " + sess::connectionLabel(*conn) + ": " +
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
                                "Connection closed for " + sess::connectionLabel(it->second) +
                                    ": " + closeReasonName(reason));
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
                (void)tok;
                client_.sendSessionClose(conn, reason);
                ended.push_back({conn.deviceId, screenGrantsMade_});
            }
            for (auto& [tok, conn] : connections_) {
                (void)tok;
                retireConnectionLocked(conn, retired);
            }
            connections_.clear();
            activeSessions_.store(0, std::memory_order_seq_cst);
        }
        unplugRetired(retired);
        bool idle = false;
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            settleRetiredLocked(retired);
            serials_.resetToExternalOnly();
            idle = busIdleLocked();
        }
        closeBusIfIdle(idle);
    }
    tellSessionsEnded(ended, endingFor(reason));
    notifyActivePads();
}

// ---- External Virtual Controllers ----

uint32_t SessionService::allocateExternalController(GamepadIdentity identity,
                                                    const ExternalGamepadFeedback* feedback) {
    uint32_t serial = 0;
    {
        std::lock_guard<TrackedMutex> topo(topoMtx_);
        releaseSettledSerials();
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            serial = serials_.allocate();
            if (serial != 0) feedback_.clearHidMotors(serial);
        }
        if (serial == 0) return 0;

        bool plugged = false;
        {
            blockingRegion("backend.lifecycle");
            if (backend_.ensureBusOpen()) {
                feedback_.installExternalFeedback(serial, feedback);
                plugged = backend_.pluginDevice(serial, identity);
                if (!plugged) feedback_.installExternalFeedback(serial, nullptr);
            }
        }
        if (!plugged) {
            bool idle = false;
            {
                std::lock_guard<TrackedMutex> lk(mtx_);
                feedback_.clearHidMotors(serial);
                serials_.release(serial);
                idle = busIdleLocked();
            }
            closeBusIfIdle(idle);
            return 0;
        }
        {
            std::lock_guard<TrackedMutex> lk(mtx_);
            serials_.markExternalActive(serial);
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
            if (!serials_.clearExternalActive(serial)) return;
            activePads_.fetch_sub(1, std::memory_order_relaxed);
        }
        feedback_.detachExternalFeedback(serial);
        std::vector<RetiredSerial> retired;
        retired.push_back(retiring(serial));
        finishTeardown(retired);
    }
    notifyActivePads();
}

// ---- Hot Input, Backend Feedback & Outbound Audio Delegation ----

bool SessionService::handleGamepadData(uint32_t token, uint8_t ctrlIdx, const InputReport& input) {
    return hotInput_.handleGamepadData(token, ctrlIdx, input);
}

void SessionService::handleHeartbeat(uint32_t token) {
    hotInput_.answerHeartbeat(token, nullptr, screenHost_.epoch, screenHost_.notices);
}

void SessionService::handleHeartbeat(uint32_t token, uint32_t clientScreenEpoch) {
    hotInput_.answerHeartbeat(token, &clientScreenEpoch, screenHost_.epoch, screenHost_.notices);
}

bool SessionService::handleMotionData(uint32_t token, uint8_t ctrlIdx, const MotionReport& report) {
    return hotInput_.handleMotionData(token, ctrlIdx, report);
}

bool SessionService::handleBatteryUpdate(uint32_t token, uint8_t ctrlIdx,
                                         const BatteryReport& report) {
    return hotInput_.handleBatteryUpdate(token, ctrlIdx, report);
}

bool SessionService::handleTouchpadData(uint32_t token, uint8_t ctrlIdx,
                                        const TouchpadReport& report) {
    return hotInput_.handleTouchpadData(token, ctrlIdx, report, isMouseControlAllowed());
}

bool SessionService::handlePointerData(uint32_t token, const TouchpadReport& report) {
    return hotInput_.handlePointerData(token, report, isMouseControlAllowed());
}

bool SessionService::handleKeyboardData(uint32_t token, const KeyboardReport& report) {
    return hotInput_.handleKeyboardData(token, report, isKeyboardControlAllowed());
}

bool SessionService::handleTextData(uint32_t token, const TextReport& report) {
    return hotInput_.handleTextData(token, report, isKeyboardControlAllowed());
}

bool SessionService::handlePointerAbsData(uint32_t token, const PointerAbsReport& report) {
    return hotInput_.handlePointerAbsData(token, report, isMouseControlAllowed());
}

bool SessionService::handlePointerRelData(uint32_t token, const PointerRelReport& report) {
    return hotInput_.handlePointerRelData(token, report, isMouseControlAllowed());
}

bool SessionService::handleTouchData(uint32_t token, const TouchReport& report) {
    return hotInput_.handleTouchData(token, report, isMouseControlAllowed());
}

bool SessionService::handlePenData(uint32_t token, const PenReport& report) {
    return hotInput_.handlePenData(token, report, isMouseControlAllowed());
}

bool SessionService::handleClipboardData(uint32_t token, const ClipboardMessage& msg) {
    if (!hotInput_.handleClipboardData(token, msg, isClipboardSyncAllowed())) return false;
    notifySessionWake();
    return true;
}

bool SessionService::handleSessionModeData(uint32_t token, const SessionModeMessage& msg) {
    if (!hotInput_.handleSessionModeData(token, msg)) return false;
    notifySessionWake();
    return true;
}

bool SessionService::handleMicAudio(uint32_t token, uint8_t ctrlIdx, uint16_t seq,
                                    const uint8_t* opus, size_t opusLen) {
    return hotInput_.handleMicAudio(token, ctrlIdx, seq, opus, opusLen, audioPolicy().mic);
}

bool SessionService::getDecryptInfo(uint32_t token, CryptoKey& outKey, uint32_t& outLastCounter,
                                    bool* outSeenCounter, int* outSlot) const {
    return hotInput_.getDecryptInfo(token, outKey, outLastCounter, outSeenCounter, outSlot);
}

void SessionService::updatePostDecrypt(uint32_t token, uint32_t counter,
                                       const std::string& clientIP, uint16_t clientPort) {
    updatePostDecryptV4(token, counter, parseIPv4Nbo(clientIP), clientPort);
}

void SessionService::updatePostDecryptV4(uint32_t token, uint32_t counter,
                                         uint32_t ipv4NetworkOrder, uint16_t clientPort,
                                         int slotHint, std::chrono::steady_clock::time_point now) {
    hotInput_.updatePostDecryptV4(token, counter, ipv4NetworkOrder, clientPort, slotHint, now);
}

bool SessionService::handleGamepadDataAndUpdate(uint32_t token, uint32_t counter,
                                                uint32_t ipv4NetworkOrder, uint16_t clientPort,
                                                uint8_t ctrlIdx, const InputReport& input,
                                                int slotHint,
                                                std::chrono::steady_clock::time_point now) {
    return hotInput_.handleGamepadDataAndUpdate(token, counter, ipv4NetworkOrder, clientPort,
                                                ctrlIdx, input, slotHint, now);
}

void SessionService::handleRumbleFromBackend(uint32_t serial, const RumbleReport& report,
                                             uint16_t wireDurationMs) {
    feedback_.handleRumbleFromBackend(serial, report, wireDurationMs);
}

void SessionService::handleLightbarFromBackend(uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
    feedback_.handleLightbarFromBackend(serial, r, g, b);
}

void SessionService::handleTriggerEffectsFromBackend(uint32_t serial,
                                                     const TriggerEffectsReport& report) {
    feedback_.handleTriggerEffectsFromBackend(serial, report);
}

void SessionService::handlePlayerLedsFromBackend(uint32_t serial, uint8_t ledMask) {
    feedback_.handlePlayerLedsFromBackend(serial, ledMask);
}

void SessionService::handleMicLedFromBackend(uint32_t serial, uint8_t state) {
    feedback_.handleMicLedFromBackend(serial, state);
}

bool SessionService::handleSpeakerAudioFromBackend(uint32_t serial, const int16_t* stereo48k,
                                                   size_t frames) {
    return outboundAudio_.handleSpeakerAudio(serial, stereo48k, frames, audioPolicy().speaker);
}

bool SessionService::handleHapticAudioFromBackend(uint32_t serial, const int16_t* stereo48k,
                                                  size_t frames) {
    return outboundAudio_.handleHapticAudio(serial, stereo48k, frames, audioPolicy().haptics);
}
