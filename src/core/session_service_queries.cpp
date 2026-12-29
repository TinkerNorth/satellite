// SPDX-License-Identifier: LGPL-3.0-or-later

// Cold-path query views, snapshots, maintenance ticks, feedback test bursts,
// and test seams for SessionService.
#include "core/session_service.h"

#include "core/ipv4_util.h"
#include "core/session/hot_publish.h"

using satellite::formatIPv4Nbo;
namespace sess = satellite::session;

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
    view.mouseControlGranted = conn->mouseControlGranted && isMouseControlAllowed();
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

int SessionService::refreshRumble() {
    std::lock_guard<TrackedMutex> lk(mtx_);
    return feedback_.refreshRumbleLocked(connections_);
}

void SessionService::sampleInputActivity(int64_t nowMs) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    for (auto& [token, conn] : connections_) {
        (void)token;
        for (Controller& ctrl : conn.controllers) {
            if (!ctrl.active) continue;
            satellite::sampleInputActivity(ctrl.input, hotInput_.inputCountFor(ctrl.serialNo),
                                           nowMs);
        }
    }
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
    info.caps = ctrl.caps;
    info.requestedType = ctrl.requestedType;
    info.composite = backend_.hasAudioPersona(ctrl.serialNo);
    info.pluggedAtMs = ctrl.pluggedAtMs;
    info.input = satellite::inputFacts(ctrl.input, hotInput_.inputCountFor(ctrl.serialNo));

    sess::FeedbackSnapshotFields fbFields;
    fbFields.lightbarKnown = ctrl.lastLightbarValid;
    fbFields.lightbarR = ctrl.lightbarR;
    fbFields.lightbarG = ctrl.lightbarG;
    fbFields.lightbarB = ctrl.lightbarB;
    fbFields.lastGameOutput = ctrl.lastGameOutput;
    fbFields.lastGameOutputAtMs = ctrl.lastGameOutputAtMs;
    fbFields.output = ctrl.output;
    feedback_.populateSnapshotFeedback(ctrl, fbFields);
    info.lightbarKnown = fbFields.lightbarKnown;
    info.lightbarR = fbFields.lightbarR;
    info.lightbarG = fbFields.lightbarG;
    info.lightbarB = fbFields.lightbarB;
    info.lastGameOutput = fbFields.lastGameOutput;
    info.lastGameOutputAtMs = fbFields.lastGameOutputAtMs;
    info.output = fbFields.output;

    RxPadView rx;
    if (!hotInput_.readRxPadForSnapshot(ctrl.serialNo, rx) || rx.gen != ctrl.plugGen) return info;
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

DeviceLinkState SessionService::linkStateAt(const Connection& conn,
                                            std::chrono::steady_clock::time_point now) {
    const auto stallThreshold =
        std::chrono::seconds(HEARTBEAT_INTERVAL_SEC * HEARTBEAT_STALL_FACTOR);
    const bool inGrace = now < conn.graceUntil;
    const bool stalled = !inGrace && now - sess::lastPacketAt(conn) > stallThreshold;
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
    snap.totalControllers = serials_.externalActiveCount();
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
    for (const auto& [tok, c] : connections_) {
        (void)tok;
        if (c.deviceId == deviceId) return true;
    }
    return false;
}

DeviceLinkState SessionService::linkStateForDevice(const std::string& deviceId) const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [tok, c] : connections_) {
        (void)tok;
        if (c.deviceId == deviceId) return linkStateAt(c, now);
    }
    return DeviceLinkState::Paired;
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

AudioStreamCounts SessionService::audioCounts() const { return outboundAudio_.counts(); }
PointerCounts SessionService::pointerCounts() const { return pointer_.counts(); }

int SessionService::totalActiveControllers() const {
    return activePads_.load(std::memory_order_relaxed);
}

int SessionService::availableSlots() const {
    std::lock_guard<TrackedMutex> lk(mtx_);
    return serials_.availableCount();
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
    for (const satellite::FeedbackLane lane : outPlan.sent) {
        feedback_.sendTestLaneLocked(*conn, ctrl, lane);
    }
    const uint8_t held = satellite::heldFeedbackLanes(outPlan.sent);
    if (held != 0) {
        feedback_.applyTestHoldLocked(ctrl, held,
                                      std::chrono::steady_clock::now() +
                                          std::chrono::milliseconds(satellite::TEST_HOLD_MS));
    }
    log_.logMsg(LogLevel::INFO, "service",
                "Test burst to controller #" + std::to_string(ctrlIdx) + " of " +
                    sess::connectionLabel(*conn) + ": " + std::to_string(outPlan.sent.size()) +
                    " sent, " + std::to_string(outPlan.skipped.size()) + " skipped");
    return true;
}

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
    hotInput_.resetMicRateWindowForTest(ctrl.serialNo, ctrl.plugGen);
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
    outboundAudio_.setLaneSeqForTest(sess::OutboundAudioLane::Speaker, ctrl.serialNo, ctrl.plugGen,
                                     seq);
}

void SessionService::setHapticSeqForTest(uint32_t token, uint8_t ctrlIdx, uint16_t seq) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    auto it = connections_.find(token);
    if (it == connections_.end() || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return;
    const Controller& ctrl = it->second.controllers[ctrlIdx];
    if (!ctrl.active) return;
    outboundAudio_.setLaneSeqForTest(sess::OutboundAudioLane::Haptic, ctrl.serialNo, ctrl.plugGen,
                                     seq);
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
void SessionService::bindReceiveThreadForTest() { hotInput_.bindReceiveThreadForTest(); }
uint64_t SessionService::foreignRxWritesForTest() const {
    return hotInput_.foreignRxWritesForTest();
}
#endif
