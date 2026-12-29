// SPDX-License-Identifier: LGPL-3.0-or-later

// Cold-path session topology convergence, teardown, HotTable publishing,
// pointer-ownership release, and timeout reaping for SessionService.
#include "core/session_service.h"

#include "core/hex.h"
#include "core/session/hot_publish.h"

#include <cstring>

namespace sess = satellite::session;

namespace {

constexpr const char* CONNECTION_ID_PREFIX = "conn_";

} // namespace

// ---- Locked Lookup & Serial Lifecycle Helpers ----

bool SessionService::findBySerialLocked(uint32_t serial, Connection*& outConn,
                                        Controller*& outCtrl) {
    for (auto& [tok, conn] : connections_) {
        (void)tok;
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
        (void)tok;
        if (conn.deviceId == deviceId) return &conn;
    }
    return nullptr;
}

Connection* SessionService::findByConnectionId(const std::string& connectionId) {
    for (auto& [tok, conn] : connections_) {
        (void)tok;
        if (conn.connectionId == connectionId) return &conn;
    }
    return nullptr;
}

const Connection* SessionService::findByConnectionId(const std::string& connectionId) const {
    for (auto& [tok, conn] : connections_) {
        (void)tok;
        if (conn.connectionId == connectionId) return &conn;
    }
    return nullptr;
}

SessionService::RetiredSerial SessionService::retiring(uint32_t serial) const {
    return RetiredSerial{serial, false, backend_.backendIdForSerial(serial)};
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
    sess::ConnectionWrite write(conn, rx_, hot_);
    conn.hot->token.store(0, std::memory_order_relaxed);
    const uint8_t cleared[CRYPTO_KEY_SIZE] = {};
    conn.hot->storeKey(cleared);
}

void SessionService::unplugRetired(std::vector<RetiredSerial>& retired) {
    bool failed = false;
    for (RetiredSerial& r : retired) {
        outboundAudio_.clearStagedCodecsForSerial(r.serial);
        blockingRegion("backend.lifecycle");
        r.unplugged = backend_.unplugDevice(r.serial);
        if (!r.unplugged) failed = true;
    }
    if (failed) notifyBackendFailure();
}

void SessionService::settleRetiredLocked(std::vector<RetiredSerial>& retired) {
    for (const RetiredSerial& r : retired) {
        feedback_.clearHidMotors(r.serial);
        if (r.unplugged) {
            serials_.release(r.serial);
            continue;
        }
        serials_.quarantine(r.serial, r.backend);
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

void SessionService::releaseSettledSerials() {
    const std::vector<SettledSerial> settled = backend_.settledSerials();
    if (settled.empty()) return;
    std::lock_guard<TrackedMutex> lk(mtx_);
    (void)serials_.releaseSettled(settled, log_);
}

int SessionService::countGlobalActiveControllers() const {
    int total = serials_.externalActiveCount();
    for (const auto& [tok, c] : connections_) {
        (void)tok;
        total += c.activeControllerCount;
    }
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
    serials_.clearAllQuarantines();
    log_.logMsg(LogLevel::INFO, "service", "Backend bus closed (no active controllers)");
}

// ---- Session Minting & HotTable Publishing ----

SessionService::RandomBytesFn SessionService::defaultRandomBytes() {
#ifdef SATELLITE_BUILD_TESTS
    static std::atomic<uint64_t> nextSeed{1ULL};
    const uint64_t seed =
        nextSeed.fetch_add(1ULL, std::memory_order_relaxed) * 0x9E3779B97F4A7C15ULL;
    return [state = seed](uint8_t* dst, size_t len) mutable {
        for (size_t off = 0; off < len; off += 8) {
            state += 0x9E3779B97F4A7C15ULL;
            uint64_t z = state;
            z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
            z ^= (z >> 31U);
            const size_t chunk = std::min<size_t>(sizeof(z), len - off);
            std::memcpy(dst + off, &z, chunk);
        }
    };
#else
    return {};
#endif
}

uint32_t SessionService::randomNonZero32Locked() {
    uint32_t value = 0U;
    for (int attempt = 0; attempt < 64 && value == 0U; ++attempt) {
        randomBytes_(reinterpret_cast<uint8_t*>(&value), sizeof(value));
    }
    return value != 0U ? value : 1U;
}

uint32_t SessionService::generateUniqueToken() {
    uint32_t token = 0;
    do { token = randomNonZero32Locked(); } while (connections_.count(token) != 0U);
    return token;
}

const char* SessionService::prepareSessionMintLocked(const std::string& deviceId,
                                                     const std::string& deviceName,
                                                     const uint8_t pairingKey[CRYPTO_KEY_SIZE],
                                                     Connection*& outExisting, SessionMint& mint) {
    if (!randomBytes_) {
        log_.logMsg(LogLevel::ERR, "service",
                    "Session refused for " + deviceName + ": CSPRNG not configured");
        return UPSERT_ERROR_RNG_UNAVAILABLE;
    }
    outExisting = findByDeviceId(deviceId);
    if (outExisting == nullptr) {
        const int slot = hot_.findFree();
        if (slot < 0) {
            log_.logMsg(LogLevel::WARN, "service",
                        "Session refused for " + deviceName + ": all " +
                            std::to_string(MAX_SESSIONS) + " session slots are in use");
            return UPSERT_ERROR_TOO_MANY_SESSIONS;
        }
        Connection& row = mint.row;
        do {
            row.connectionId = CONNECTION_ID_PREFIX + hexEncodeBE32(randomNonZero32Locked());
        } while (findByConnectionId(row.connectionId) != nullptr);
        row.deviceId = deviceId;
        row.hot = &hot_.slots[static_cast<size_t>(slot)];
        row.slot = slot;
        row.row = ++nextRow_;
        row.connectedAt = std::chrono::steady_clock::now();
    }
    mint.token = generateUniqueToken();
    const size_t saltLen =
        (mint.saltLen == SESSION_SALT_SIZE_V7) ? SESSION_SALT_SIZE_V7 : SESSION_SALT_SIZE;
    mint.saltLen = saltLen;
    randomBytes_(mint.salt, saltLen);
    if (keyDeriverEx_) {
        keyDeriverEx_(pairingKey, mint.salt, saltLen, mint.token, mint.key);
    } else if (keyDeriver_) {
        keyDeriver_(pairingKey, mint.salt, mint.token, mint.key);
    } else {
        std::memcpy(mint.key, pairingKey, CRYPTO_KEY_SIZE);
    }
    return nullptr;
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
    sess::ConnectionWrite write(conn, rx_, hot_);
    publishSessionKeyLocked(conn, now);
    write.close();
    hot_.publish(conn.slot, conn.token);
    feedback_.sendSeededRumbleLocked(conn);
}

void SessionService::publishControllersLocked(Connection& conn) {
    if (sess::controllersPublished(conn)) return;
    sess::ConnectionWrite(conn, rx_, hot_).close();
    feedback_.sendSeededRumbleLocked(conn);
}

void SessionService::resetControllerStreamState(Controller& ctrl) {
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
    ctrl.pluggedAtMs = sess::wallClockMs();
    ctrl.input =
        satellite::startInputActivity(hotInput_.inputCountFor(ctrl.serialNo), ctrl.pluggedAtMs);
    ctrl.plugGen = ++nextPlugGen_;
    if (ctrl.plugGen == 0) ctrl.plugGen = ++nextPlugGen_;
    ctrl.pointerStamp = takePointerStampLocked();
    feedback_.resetHotForSerial(ctrl.serialNo, ctrl.plugGen);
}

// ---- Topology Execution & Pad Commits ----

void SessionService::removePadLocked(Connection& conn, Controller& ctrl,
                                     std::vector<RetiredSerial>& retired) {
    log_.logMsg(LogLevel::INFO, "service",
                "Controller #" + std::to_string(ctrl.index) + " removed from " +
                    sess::connectionLabel(conn));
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

void SessionService::plugPads(TopologyChange& change, bool secondRound) {
    if (!secondRound && audioCodecs_ != nullptr) {
        for (const PadChange& pad : change.pads) {
            if (pad.kind == PadChange::Kind::Update && pad.serial != 0 &&
                (pad.addedMicCap || pad.addedSpeakerCap || pad.addedHapticCap)) {
                outboundAudio_.stageCodecsForSerial(pad.serial, pad.addedMicCap,
                                                    pad.addedSpeakerCap, pad.addedHapticCap);
            }
        }
    }
    bool wanted = false;
    for (const PadChange& pad : change.pads) {
        wanted = wanted || sess::plugsInRound(pad, secondRound);
    }
    if (!wanted) return;
    if (!backend_.isBusOpen()) {
        blockingRegion("backend.lifecycle");
        if (backend_.ensureBusOpen()) change.busReopened = true;
    }
    const bool busOpen = backend_.isBusOpen();
    bool failed = !busOpen;
    for (PadChange& pad : change.pads) {
        if (!sess::plugsInRound(pad, secondRound)) continue;
        pad.busDown = !busOpen;
        if (!busOpen) continue;
        blockingRegion("backend.lifecycle");
        pad.plugged = backend_.pluginDevicePreferring(pad.serial, controllerIdentity(pad.desc.type),
                                                      pad.desc.preferredBackend);
        if (pad.plugged) {
            outboundAudio_.stageCodecsForSerial(pad.serial, (pad.desc.caps & CAP_MIC) != 0,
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
        serials_.clearAllQuarantines();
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
    const uint8_t mode = sess::safeTouchpadMode(desc.touchpadMode);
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
    ctrl.touchpadMode = sess::safeTouchpadMode(desc.touchpadMode);
    ctrl.preferredBackend = desc.preferredBackend;
    resetControllerStreamState(ctrl);
}

void SessionService::bindPadLocked(Connection& conn, Controller& ctrl, const PadChange& pad) {
    ctrl.index = pad.desc.ctrlIdx;
    ctrl.serialNo = pad.serial;
    ctrl.active = true;
    takeDescriptorLocked(ctrl, pad.desc);
    feedback_.seedRumbleLocked(ctrl);
    adjustActivePadsLocked(conn, 1);
    conn.epoch++;
}

void SessionService::addPadLocked(Connection& conn, Controller& ctrl, PadChange& pad) {
    if (pad.plugged) {
        bindPadLocked(conn, ctrl, pad);
        log_.logMsg(LogLevel::INFO, "service",
                    "Controller #" + std::to_string(pad.desc.ctrlIdx) + " plugged as " +
                        controllerTypeLabel(pad.desc.type) + " (serial " +
                        std::to_string(pad.serial) + ") for " + sess::connectionLabel(conn));
        return;
    }
    feedback_.clearHidMotors(pad.serial);
    serials_.release(pad.serial);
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
        feedback_.clearHidMotors(pad.serial);
        serials_.release(pad.serial);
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
    feedback_.seedRumbleLocked(ctrl);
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
    feedback_.clearHidMotors(pad.serial);
    serials_.release(pad.serial);
    pad.result = APPLY_ERR_PLUGIN_FAIL;
    log_.logMsg(LogLevel::ERR, "service",
                pad.serial == 0
                    ? "Replug fallback failed to unplug controller #" + index + "; slot lost"
                    : "Replug fallback plug failed for controller #" + index + "; slot lost");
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
        const auto onAlloc = [this](uint32_t s) { feedback_.clearHidMotors(s); };
        if (!sess::allocateWaiting(change, serials_, onAlloc)) return;
    }
    plugPads(change, true);
    std::lock_guard<TrackedMutex> lk(mtx_);
    commitPadsLocked(conn, change, true);
    publishControllersLocked(conn);
}

// ---- Pointer Release Helpers ----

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

// ---- Lost-Pad Recovery & Reaper ----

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
                "Controller #" + std::to_string(ctrl->index) + " of " +
                    sess::connectionLabel(*conn) +
                    " lost its virtual device; Satellite unplugs it so " + conn->deviceName +
                    " plugs it again");
    vacatePadLocked(*conn, *ctrl, retired);
    publishControllersLocked(*conn);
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
        const auto now = std::chrono::steady_clock::now();
        const auto timeout = std::chrono::seconds(HEARTBEAT_INTERVAL_SEC * HEARTBEAT_MISS_MAX);

        for (auto it = connections_.begin(); it != connections_.end();) {
            Connection& conn = it->second;
            const auto lastPacket = sess::lastPacketAt(conn);
            const auto silentFor =
                std::chrono::duration_cast<std::chrono::seconds>(now - lastPacket);
            if (now - lastPacket > timeout && now > conn.graceUntil) {
                log_.logMsg(LogLevel::INFO, "service",
                            "Reaper: timed out connection for " + sess::connectionLabel(conn) +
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
                                "Link to " + sess::connectionLabel(conn) +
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
