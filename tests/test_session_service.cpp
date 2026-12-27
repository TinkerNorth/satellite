// SPDX-License-Identifier: LGPL-3.0-or-later

// SessionService under the declarative contract (docs/contract.md): session
// upsert/converge, transactional replug, serial lifecycle (round-robin +
// quarantine), epoch/bitmap reconcile material, close-notify ordering,
// liveness grace + reap, host-feature grants, and the data streams.
// Pure codec coverage (IPv4 util, touchpad/motion wire decode) lives in the
// dedicated test_ipv4_util / test_codecs suites.
#include "../src/core/session_service.h"
#include "../src/core/touchpad_codec.h"
#include "../src/core/gamepad_backend.h"
#include "../src/core/ipv4_util.h"
// The real codec, not a fake: the audio suites decode actual Opus produced by
// the same wrapper the client's encoder mirrors, so a stub that happened to
// agree with a wrong implementation cannot hide behind them.
#include "../src/adapters/audio/opus_codec.h"
#include "../src/core/audio/haptic_envelope.h"
#include <atomic>
#include <cstddef>
#include <functional>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <chrono>
#include <unordered_map>

#include "test_util.h"
#include "core/bits.h"

namespace bits = satellite::bits;

// A DS4/DualSense slot has a touchpad surface; Xbox and Switch Pro do not. The
// mock mirrors that so a touchpad routed to a non-touchpad slot reads as dropped.
static bool identityHasTouchpad(GamepadIdentity id) {
    return id == GamepadIdentity::DS4 || id == GamepadIdentity::DualSense ||
           id == GamepadIdentity::DualSenseEdge;
}

struct MockViGem : IGamepadPort {
    std::atomic<bool> busOpen{false};
    bool ensureBusReturnVal = true;
    bool pluginReturnVal = true;
    bool submitReturnVal = true;
    bool unplugReturnVal = true;
    bool supportsRelativeMouseVal = true;

    int ensureBusCalls = 0;
    int closeBusCalls = 0;
    int pluginCalls = 0;
    int pluginDS4Calls = 0;
    int unplugCalls = 0;
    int submitCalls = 0;
    int submitDS4Calls = 0;
    int setRumbleCallbackCalls = 0;
    int submitMotionCalls = 0;
    int submitBatteryCalls = 0;
    int submitTouchpadCalls = 0;
    int submitRelativeMouseCalls = 0;
    int setLightbarCallbackCalls = 0;
    int recheckDriversCalls = 0;

    bool submitMotionReturnVal = true;
    bool submitBatteryReturnVal = true;
    bool submitTouchpadReturnVal = true;
    bool submitRelativeMouseReturnVal = true;

    std::vector<uint32_t> pluggedSerials;
    std::vector<uint32_t> unpluggedSerials;
    // Adapter truth for isDevicePlugged, maintained by plugin/unplug; a test can
    // erase entries to simulate a target that vanished driver-side.
    std::set<uint32_t> pluggedSet;
    mutable std::mutex pluggedMtx;
    GamepadReport lastSubmittedReport{};
    uint32_t lastSubmittedExtButtons = 0;
    uint32_t lastMotionSerial = 0;
    MotionReport lastMotion{};
    uint32_t lastBatterySerial = 0;
    BatteryReport lastBattery{};
    uint32_t lastTouchpadSerial = 0;
    TouchpadReport lastTouchpad{};
    int lastMouseDx = 0;
    int lastMouseDy = 0;
    bool lastMouseButton = false;
    bool lastMouseRight = false;
    bool lastMouseMiddle = false;
    int lastMouseWheel = 0;
    std::vector<std::thread::id> mouseCallers;
    std::vector<std::thread::id> micCallers;
    std::vector<MouseButtons> mouseButtonLog;
    // Tests synthesize "the platform fired a notification" by invoking these via
    // fireRumble / fireLightbar.
    RumbleCallback capturedRumbleCb;
    LightbarCallback capturedLightbarCb;
    std::function<void(uint32_t)> onPlugged;

    // Identity recorded per serial at plug (several tests assert which pad was
    // plugged); lastIdentity is the most recent plug's.
    std::unordered_map<uint32_t, GamepadIdentity> identityBySerial;
    GamepadIdentity lastIdentity = GamepadIdentity::Xbox;
    // Identities this backend refuses (empty = fully capable). A test inserts
    // one to drive the APPLY_ERR_INVALID_TYPE path.
    std::set<GamepadIdentity> unsupportedIdentities;
    GamepadIdentity identityFor(uint32_t serial) const {
        auto it = identityBySerial.find(serial);
        return it != identityBySerial.end() ? it->second : GamepadIdentity::Xbox;
    }

    bool ensureBusOpen() override {
        ensureBusCalls++;
        if (ensureBusReturnVal) busOpen = true;
        return ensureBusReturnVal;
    }
    void closeBus() override {
        closeBusCalls++;
        busOpen = false;
        std::lock_guard<std::mutex> lk(pluggedMtx);
        pluggedSet.clear();
    }
    bool isBusOpen() const override { return busOpen; }
    void recheckDrivers() override { recheckDriversCalls++; }
    bool pluginDevice(uint32_t serial, GamepadIdentity identity) override {
        // Split the tally by identity so existing Xbox-vs-DS4 plug-count asserts
        // still read; DualSense/SwitchPro plugs are asserted via identityFor.
        if (identity == GamepadIdentity::DS4) {
            pluginDS4Calls++;
        } else {
            pluginCalls++;
        }
        lastIdentity = identity;
        identityBySerial[serial] = identity;
        pluggedSerials.push_back(serial);
        {
            std::lock_guard<std::mutex> lk(pluggedMtx);
            if (pluginReturnVal) pluggedSet.insert(serial);
        }
        if (pluginReturnVal && onPlugged) onPlugged(serial);
        return pluginReturnVal;
    }
    bool supportsIdentity(GamepadIdentity identity) const override {
        return unsupportedIdentities.count(identity) == 0;
    }
    bool unplugDevice(uint32_t serial) override {
        unplugCalls++;
        unpluggedSerials.push_back(serial);
        std::lock_guard<std::mutex> lk(pluggedMtx);
        pluggedSet.erase(serial);
        lostSet.erase(serial);
        return unplugReturnVal;
    }
    bool isDevicePlugged(uint32_t serial) const override {
        std::lock_guard<std::mutex> lk(pluggedMtx);
        return pluggedSet.count(serial) != 0;
    }
    bool submitReport(uint32_t serial, const GamepadReport& r) override {
        InputReport input;
        input.pad = r;
        return submitInput(serial, input);
    }
    bool submitInput(uint32_t serial, const InputReport& input) override {
        // Route the tally by the serial's plugged identity so "XUSB vs DS4"
        // stays observable under the unified submit.
        if (identityFor(serial) == GamepadIdentity::DS4) {
            submitDS4Calls++;
        } else {
            submitCalls++;
        }
        lastSubmittedReport = input.pad;
        lastSubmittedExtButtons = input.extButtons;
        return submitReturnVal;
    }
    void setRumbleCallback(RumbleCallback cb) override {
        setRumbleCallbackCalls++;
        capturedRumbleCb = std::move(cb);
    }
    void fireRumble(uint32_t serial, const RumbleReport& r) {
        if (capturedRumbleCb) capturedRumbleCb(serial, r);
    }
    bool submitMotion(uint32_t serial, const MotionReport& r) override {
        submitMotionCalls++;
        lastMotionSerial = serial;
        lastMotion = r;
        return submitMotionReturnVal;
    }
    bool submitBattery(uint32_t serial, const BatteryReport& r) override {
        submitBatteryCalls++;
        lastBatterySerial = serial;
        lastBattery = r;
        return submitBatteryReturnVal;
    }
    bool submitTouchpad(uint32_t serial, const TouchpadReport& r) override {
        submitTouchpadCalls++;
        lastTouchpadSerial = serial;
        lastTouchpad = r;
        // Real backends land touchpad only on a DS4/DualSense surface; Xbox and
        // Switch Pro slots have no touchpad node and drop it.
        return submitTouchpadReturnVal && identityHasTouchpad(identityFor(serial));
    }
    bool submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) override {
        submitRelativeMouseCalls++;
        mouseCallers.push_back(std::this_thread::get_id());
        mouseButtonLog.push_back(buttons);
        lastMouseDx = dx;
        lastMouseDy = dy;
        lastMouseButton = buttons.left;
        lastMouseRight = buttons.right;
        lastMouseMiddle = buttons.middle;
        lastMouseWheel = wheelV;
        return submitRelativeMouseReturnVal;
    }
    bool supportsRelativeMouse() const override { return supportsRelativeMouseVal; }
    void setLightbarCallback(const LightbarCallback& cb) override {
        setLightbarCallbackCalls++;
        capturedLightbarCb = cb;
    }
    void fireLightbar(uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
        if (capturedLightbarCb) capturedLightbarCb(serial, r, g, b);
    }
    void setTriggerEffectsCallback(const TriggerEffectsCallback& cb) override {
        setTriggerEffectsCallbackCalls++;
        capturedTriggerEffectsCb = cb;
    }
    void fireTriggerEffects(uint32_t serial, const TriggerEffectsReport& report) {
        if (capturedTriggerEffectsCb) capturedTriggerEffectsCb(serial, report);
    }
    void setPlayerLedsCallback(const PlayerLedsCallback& cb) override {
        setPlayerLedsCallbackCalls++;
        capturedPlayerLedsCb = cb;
    }
    void firePlayerLeds(uint32_t serial, uint8_t mask) {
        if (capturedPlayerLedsCb) capturedPlayerLedsCb(serial, mask);
    }
    void setSpeakerAudioCallback(const SpeakerAudioCallback& cb) override {
        setSpeakerAudioCallbackCalls++;
        capturedSpeakerAudioCb = cb;
    }
    void fireSpeakerAudio(uint32_t serial, const int16_t* pcm, size_t frames) {
        if (capturedSpeakerAudioCb) capturedSpeakerAudioCb(serial, pcm, frames);
    }
    void setHapticAudioCallback(const HapticAudioCallback& cb) override {
        setHapticAudioCallbackCalls++;
        capturedHapticAudioCb = cb;
    }
    void fireHapticAudio(uint32_t serial, const int16_t* pcm, size_t frames) {
        if (capturedHapticAudioCb) capturedHapticAudioCb(serial, pcm, frames);
    }
    void setMicLedCallback(const MicLedCallback& cb) override {
        setMicLedCallbackCalls++;
        capturedMicLedCb = cb;
    }
    void fireMicLed(uint32_t serial, uint8_t state) {
        if (capturedMicLedCb) capturedMicLedCb(serial, state);
    }
    bool submitMicAudioPcm(uint32_t serial, const int16_t* mono48k, size_t samples) override {
        submitMicAudioCalls++;
        micCallers.push_back(std::this_thread::get_id());
        lastMicAudioSerial = serial;
        lastMicAudioSamples = samples;
        lastMicAudioPcm.assign(mono48k, mono48k + samples);
        // Per submission, because one packet can flush several frames at once
        // (a concealed gap plus the packets behind it) and only the tail would
        // otherwise be observable.
        micAudioEnergies.push_back(meanSquare(mono48k, samples));
        return submitMicAudioReturnVal;
    }

    static double meanSquare(const int16_t* pcm, size_t samples) {
        if (samples == 0) return 0.0;
        double sum = 0.0;
        for (size_t i = 0; i < samples; i++) sum += static_cast<double>(pcm[i]) * pcm[i];
        return sum / static_cast<double>(samples);
    }

    // Mean square of the last PCM handed over. Distinguishes "the decoder ran"
    // from "a zeroed buffer was submitted", which a call count cannot.
    double lastMicAudioEnergy() const {
        return meanSquare(lastMicAudioPcm.data(), lastMicAudioPcm.size());
    }

    int setTriggerEffectsCallbackCalls = 0;
    int setPlayerLedsCallbackCalls = 0;
    int setSpeakerAudioCallbackCalls = 0;
    int setHapticAudioCallbackCalls = 0;
    int setMicLedCallbackCalls = 0;
    int submitMicAudioCalls = 0;
    uint32_t lastMicAudioSerial = 0;
    size_t lastMicAudioSamples = 0;
    std::vector<int16_t> lastMicAudioPcm;
    std::vector<double> micAudioEnergies;
    bool submitMicAudioReturnVal = true;
    TriggerEffectsCallback capturedTriggerEffectsCb;
    PlayerLedsCallback capturedPlayerLedsCb;
    SpeakerAudioCallback capturedSpeakerAudioCb;
    HapticAudioCallback capturedHapticAudioCb;
    MicLedCallback capturedMicLedCb;

    // Default mirrors real Windows/Linux: the motion-capable types
    // (controllerTypeHasMotion) have an IMU sink, Xbox does not.
    std::unordered_map<uint8_t, bool> supportsMotionForTypeMap{
        {CONTROLLER_TYPE_XBOX, false},          {CONTROLLER_TYPE_PLAYSTATION, true},
        {CONTROLLER_TYPE_DUALSENSE, true},      {CONTROLLER_TYPE_SWITCHPRO, true},
        {CONTROLLER_TYPE_DUALSENSE_EDGE, true},
    };
    bool supportsMotionForType(uint8_t controllerType) const override {
        auto it = supportsMotionForTypeMap.find(controllerType);
        return it != supportsMotionForTypeMap.end() ? it->second : false;
    }

    // Default true; tests flip a serial's entry to exercise the kernel-rejected path.
    std::unordered_map<uint32_t, bool> motionBackendOkMap;
    bool motionBackendOk(uint32_t serial) const override {
        auto it = motionBackendOkMap.find(serial);
        return it != motionBackendOkMap.end() ? it->second : true;
    }

    // What the HIDMaestro watch reports: a lost serial is listed while it is
    // still plugged, and a disabled one is asked about by serial.
    std::set<uint32_t> lostSet;
    std::set<uint32_t> disabledSet;
    mutable int lostReads = 0;
    bool anyLost() const override {
        std::lock_guard<std::mutex> lk(pluggedMtx);
        for (const uint32_t serial : lostSet) {
            if (pluggedSet.count(serial) != 0) return true;
        }
        return false;
    }
    std::vector<uint32_t> lostSerials() const override {
        lostReads++;
        std::vector<uint32_t> lost;
        {
            std::lock_guard<std::mutex> lk(pluggedMtx);
            for (const uint32_t serial : lostSet) {
                if (pluggedSet.count(serial) != 0) lost.push_back(serial);
            }
        }
        // What happens between this read and the core acting on it.
        if (afterLostRead) afterLostRead();
        return lost;
    }
    std::function<void()> afterLostRead;
    std::set<uint32_t> audioDisabledSet;
    HostDisabled hostDisabled(uint32_t serial) const override {
        HostDisabled d;
        d.input = disabledSet.count(serial) != 0;
        d.audio = audioDisabledSet.count(serial) != 0;
        return d;
    }

    // The serials a new helper has since swept, reported once and named by the
    // backend that saw them through; and how often the core asked, which it
    // does inside topology changes only.
    std::vector<SettledSerial> settledSet;
    int settledCalls = 0;
    std::vector<SettledSerial> settledSerials() override {
        settledCalls++;
        return std::exchange(settledSet, {});
    }
    // The serials whose persona carries the pad's audio function.
    std::set<uint32_t> audioPersonaSet;
    bool hasAudioPersona(uint32_t serial) const override {
        return audioPersonaSet.count(serial) != 0;
    }
    // The backend a plugged serial belongs to, as the mux names it.
    std::string serialBackend = "hidmaestro";
    const char* backendIdForSerial(uint32_t serial) const override {
        return isDevicePlugged(serial) ? serialBackend.c_str() : "";
    }
};

struct MockClient : IClientPort {
    int heartbeatAckCalls = 0;
    uint32_t lastAckToken = 0;
    uint64_t lastAckAddr = 0;
    bool lastAckBackendAvailable = false;
    uint8_t lastAckTotalControllers = 0;
    uint16_t lastAckEpoch = 0;
    uint16_t lastAckBitmap = 0;

    int sessionCloseCalls = 0;
    std::vector<std::pair<uint32_t, uint8_t>> closeNotifies; // (token, reason)
    // Optional ordering probe, fired inside sendSessionClose (e.g. to assert
    // the notify precedes teardown's unplugs).
    std::function<void()> onSessionClose;
    std::function<void(const Connection&)> onRumble;

    int rumbleCalls = 0;
    int lightbarCalls = 0;

    uint32_t lastRumbleConnToken = 0;
    uint8_t lastRumbleCtrlIdx = 0;
    RumbleReport lastRumble{};

    uint32_t lastLightbarConnToken = 0;
    uint8_t lastLightbarCtrlIdx = 0;
    uint8_t lastLightbarR = 0;
    uint8_t lastLightbarG = 0;
    uint8_t lastLightbarB = 0;

    // The real ClientAdapter reaches only a token whose address one of that
    // session's datagrams taught it, and drops a send to any other token as
    // unroutable. The delivered* counts are what a client can have received.
    int deliveredLightbars = 0;
    int deliveredTriggerEffects = 0;
    int deliveredPlayerLeds = 0;
    int deliveredMicLeds = 0;
    int deliveredRumbles = 0;

    static uint64_t addressOf(const Connection& conn) {
        return conn.hot->clientAddr.load(std::memory_order_acquire);
    }
    bool reaches(const Connection& conn) const { return addressOf(conn) != 0; }

    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint& to, bool backendAvailable,
                          uint8_t totalActiveControllers, uint16_t epoch,
                          uint16_t activeBitmap) override {
        heartbeatAckCalls++;
        lastAckToken = to.token;
        lastAckAddr = to.slot->clientAddr.load(std::memory_order_acquire);
        lastAckBackendAvailable = backendAvailable;
        lastAckTotalControllers = totalActiveControllers;
        lastAckEpoch = epoch;
        lastAckBitmap = activeBitmap;
    }
    void sendSessionClose(const Connection& conn, uint8_t reason) override {
        sessionCloseCalls++;
        closeNotifies.push_back({conn.token, reason});
        if (onSessionClose) onSessionClose();
    }
    void sendRumble(const Connection& conn, uint8_t ctrlIdx, const RumbleReport& report) override {
        if (onRumble) onRumble(conn);
        rumbleCalls++;
        if (reaches(conn)) deliveredRumbles++;
        lastRumbleConnToken = conn.token;
        lastRumbleCtrlIdx = ctrlIdx;
        lastRumble = report;
    }
    void sendLightbar(const Connection& conn, uint8_t ctrlIdx, uint8_t r, uint8_t g,
                      uint8_t b) override {
        lightbarCalls++;
        if (reaches(conn)) deliveredLightbars++;
        lastLightbarConnToken = conn.token;
        lastLightbarCtrlIdx = ctrlIdx;
        lastLightbarR = r;
        lastLightbarG = g;
        lastLightbarB = b;
    }
    void sendTriggerEffects(const Connection& conn, uint8_t ctrlIdx,
                            const TriggerEffectsReport& report) override {
        triggerEffectsCalls++;
        if (reaches(conn)) deliveredTriggerEffects++;
        lastTriggerEffectsConnToken = conn.token;
        lastTriggerEffectsCtrlIdx = ctrlIdx;
        lastTriggerEffects = report;
    }
    void sendPlayerLeds(const Connection& conn, uint8_t ctrlIdx, uint8_t ledMask) override {
        playerLedsCalls++;
        if (reaches(conn)) deliveredPlayerLeds++;
        lastPlayerLedsConnToken = conn.token;
        lastPlayerLedsCtrlIdx = ctrlIdx;
        lastPlayerLeds = ledMask;
    }
    void sendSpeakerAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                          const uint8_t* opus, size_t opusLen) override {
        speakerAudioCalls++;
        lastSpeakerAudioConnToken = to.token;
        lastSpeakerAudioCtrlIdx = ctrlIdx;
        lastSpeakerAudioSeq = seq;
        lastSpeakerAudioOpus.assign(opus, opus + opusLen);
    }
    void sendHapticAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                         const uint8_t* opus, size_t opusLen) override {
        hapticAudioCalls++;
        lastHapticAudioConnToken = to.token;
        lastHapticAudioCtrlIdx = ctrlIdx;
        lastHapticAudioSeq = seq;
        lastHapticAudioOpus.assign(opus, opus + opusLen);
    }
    void sendMicLed(const Connection& conn, uint8_t ctrlIdx, uint8_t state) override {
        micLedCalls++;
        if (reaches(conn)) deliveredMicLeds++;
        lastMicLedConnToken = conn.token;
        lastMicLedCtrlIdx = ctrlIdx;
        lastMicLedState = state;
    }
    void sendPointerRefused(const SessionEndpoint& to, uint8_t state) override {
        std::lock_guard<std::mutex> lk(pointerRefusedMtx);
        pointerRefusedEvents.emplace_back(to.token, state);
    }

    std::vector<std::pair<uint32_t, uint8_t>> snapshotPointerRefused() const {
        std::lock_guard<std::mutex> lk(pointerRefusedMtx);
        return pointerRefusedEvents;
    }

    mutable std::mutex pointerRefusedMtx;
    std::vector<std::pair<uint32_t, uint8_t>> pointerRefusedEvents;

    int speakerAudioCalls = 0;
    uint32_t lastSpeakerAudioConnToken = 0;
    uint8_t lastSpeakerAudioCtrlIdx = 0;
    uint16_t lastSpeakerAudioSeq = 0;
    std::vector<uint8_t> lastSpeakerAudioOpus;

    int hapticAudioCalls = 0;
    uint32_t lastHapticAudioConnToken = 0;
    uint8_t lastHapticAudioCtrlIdx = 0;
    uint16_t lastHapticAudioSeq = 0;
    std::vector<uint8_t> lastHapticAudioOpus;

    int micLedCalls = 0;
    uint32_t lastMicLedConnToken = 0;
    uint8_t lastMicLedCtrlIdx = 0;
    uint8_t lastMicLedState = 0;

    int triggerEffectsCalls = 0;
    uint32_t lastTriggerEffectsConnToken = 0;
    uint8_t lastTriggerEffectsCtrlIdx = 0;
    TriggerEffectsReport lastTriggerEffects{};

    int playerLedsCalls = 0;
    uint32_t lastPlayerLedsConnToken = 0;
    uint8_t lastPlayerLedsCtrlIdx = 0;
    uint8_t lastPlayerLeds = 0;
};

struct MockLog : ILogPort {
    int logCalls = 0;
    std::vector<std::string> messages;

    void logMsg(LogLevel, const std::string&, const std::string& msg) override {
        logCalls++;
        messages.push_back(msg);
    }
    bool contains(const std::string& needle) const {
        for (auto& m : messages) {
            if (m.find(needle) != std::string::npos) return true;
        }
        return false;
    }
    // For the once-per-session-per-cause drop lines: presence is not enough,
    // the point is that a repeated cause does NOT repeat the line.
    int countContaining(const std::string& needle) const {
        int n = 0;
        for (auto& m : messages) {
            if (m.find(needle) != std::string::npos) n++;
        }
        return n;
    }
};

static const CryptoKey TEST_KEY = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
                                   17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

static ControllerDescriptor makeDesc(uint8_t idx, uint8_t type = CONTROLLER_TYPE_XBOX,
                                     uint16_t caps = 0, uint8_t touchpadMode = TOUCHPAD_MODE_OFF) {
    ControllerDescriptor d;
    d.ctrlIdx = idx;
    d.type = type;
    d.caps = caps;
    d.touchpadMode = touchpadMode;
    return d;
}

static SessionUpsertResult
upsert(SessionService& svc, const std::vector<ControllerDescriptor>& descriptors = {},
       const std::string& devId = "dev1", const std::string& devName = "TestDevice",
       bool mouseControl = false, int protocolVersion = PROTOCOL_VERSION) {
    return svc.upsertSession(devId, devName, "192.168.1.100", TEST_KEY, descriptors, mouseControl,
                             protocolVersion);
}

static bool routeTouch(SessionService& svc, uint32_t token, uint8_t index,
                       const TouchpadReport& report) {
    const bool routed = svc.handleTouchpadData(token, index, report);
    const bool injected = svc.drainPointerForTest();
    return routed && injected;
}

static bool deliverMic(SessionService& svc, uint32_t token, uint8_t index, uint16_t seq,
                       const uint8_t* opus, size_t opusLen) {
    const bool handed = svc.handleMicAudio(token, index, seq, opus, opusLen);
    const bool accepted = svc.drainMicForTest();
    return handed && accepted;
}

static void test_upsert_recordsProtocolVersion() {
    TEST("upsert: the negotiated protocol version rides the result and the snapshot");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0)}, "dev1", "D", false, 1);
    EXPECT_EQ(r1.protocolVersion, 1);
    auto snap1 = svc.getConnectionsSnapshot();
    EXPECT_EQ(snap1.connections.size(), size_t{1});
    if (!snap1.connections.empty()) EXPECT_EQ(snap1.connections[0].protocolVersion, 1);

    // A re-PUT from an updated client raises the session in place.
    auto r2 = upsert(svc, {makeDesc(0)}, "dev1", "D", false, PROTOCOL_VERSION);
    EXPECT_EQ(r2.protocolVersion, PROTOCOL_VERSION);
    auto snap2 = svc.getConnectionsSnapshot();
    if (!snap2.connections.empty()) {
        EXPECT_EQ(snap2.connections[0].protocolVersion, PROTOCOL_VERSION);
    }
}

static void test_upsert_createsSession() {
    TEST("upsert: creates a session row");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    EXPECT(r.ok);
    EXPECT(r.token != 0);
    EXPECT_EQ(r.connectionId.substr(0, 5), std::string("conn_"));
    EXPECT_EQ(r.maxControllers, 16);
    EXPECT_EQ((int)r.controllers.size(), 0);
    EXPECT(svc.isDeviceConnected("dev1"));
    EXPECT(log.logCalls > 0);
}

static void test_upsert_connectionIdIsConnAndEightHexDigits() {
    TEST("upsert: the connection id is conn_ and eight lowercase hex digits");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto r = upsert(svc);
    const std::string prefix = "conn_";
    const size_t hexDigits = 8;
    EXPECT_EQ(r.connectionId.size(), prefix.size() + hexDigits);
    EXPECT_EQ(r.connectionId.rfind(prefix, 0), size_t{0});
    EXPECT(r.connectionId.find_first_not_of("0123456789abcdef", prefix.size()) ==
           std::string::npos);
}

static void test_upsert_zeroControllerSessionIsValid() {
    TEST("upsert: zero-controller session is valid and persists");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {});
    EXPECT(r.ok);
    EXPECT_EQ(vigem.pluginCalls + vigem.pluginDS4Calls, 0);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT_EQ((int)snap.connections.size(), 1);
    EXPECT_EQ(snap.connections[0].activeControllerCount, 0);
}

static void test_upsert_idempotent_stableConnectionId_rotatingToken() {
    TEST("upsert: same device twice: same connectionId, token rotates, no pad churn");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0)});
    EXPECT_EQ(vigem.pluginCalls, 1);
    auto r2 = upsert(svc, {makeDesc(0)});
    EXPECT(r2.ok);
    EXPECT_EQ(r2.connectionId, r1.connectionId);
    EXPECT(r2.token != r1.token);
    // The converge matched the existing slot: no unplug, no second plug.
    EXPECT_EQ(vigem.pluginCalls, 1);
    EXPECT_EQ(vigem.unplugCalls, 0);
    // Exactly one row remains.
    auto snap = svc.getConnectionsSnapshot();
    EXPECT_EQ((int)snap.connections.size(), 1);
    // The old token is dead, the new one routes.
    CryptoKey key{};
    uint32_t ctr = 0;
    EXPECT(!svc.getDecryptInfo(r1.token, key, ctr));
    EXPECT(svc.getDecryptInfo(r2.token, key, ctr));
}

static void test_upsert_rotation_notifiesOldTokenReplaced() {
    TEST("upsert: rotation sends close-notify(replaced) on the OLD token");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc);
    auto r2 = upsert(svc);
    EXPECT_EQ(client.sessionCloseCalls, 1);
    EXPECT_EQ(client.closeNotifies[0].first, r1.token);
    EXPECT_EQ((int)client.closeNotifies[0].second, (int)CLOSE_REASON_REPLACED);
    // The notify names the old token; the replacement got a fresh one.
    EXPECT(r2.token != r1.token);
}

static void test_upsert_saltAndCounterRotate() {
    TEST("upsert: fresh salt + counter reset on every PUT");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc);
    // Advance the counter as packets would.
    svc.updatePostDecryptV4(r1.token, 42, 0x0100007f, 5555);
    auto r2 = upsert(svc);
    CryptoKey key{};
    uint32_t ctr = 999;
    EXPECT(svc.getDecryptInfo(r2.token, key, ctr));
    EXPECT_EQ(ctr, (uint32_t)0); // replay window restarts with the fresh key
    EXPECT(std::memcmp(r1.sessionSalt, r2.sessionSalt, SESSION_SALT_SIZE) != 0);
}

static void test_replay_seenFlagStartsClear() {
    TEST("getDecryptInfo: a fresh session reports no counter accepted yet");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    CryptoKey key{};
    uint32_t ctr = 999;
    bool seen = true;
    EXPECT(svc.getDecryptInfo(r.token, key, ctr, &seen));
    EXPECT_EQ(ctr, (uint32_t)0);
    EXPECT(!seen);
}

static void test_replay_counterZeroMarksSeen() {
    TEST("getDecryptInfo: an accepted counter 0 is distinguishable from none accepted");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    svc.updatePostDecryptV4(r.token, 0, 0x0100007f, 5555);

    CryptoKey key{};
    uint32_t ctr = 999;
    bool seen = false;
    EXPECT(svc.getDecryptInfo(r.token, key, ctr, &seen));
    EXPECT_EQ(ctr, (uint32_t)0);
    EXPECT(seen);
}

static void test_replay_gamepadPathMarksSeen() {
    TEST("handleGamepadDataAndUpdate: the fused path marks the session seen");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    const InputReport rpt{};
    EXPECT(svc.handleGamepadDataAndUpdate(r.token, 0, 0x0100007f, 4242, 0, rpt));

    CryptoKey key{};
    uint32_t ctr = 999;
    bool seen = false;
    EXPECT(svc.getDecryptInfo(r.token, key, ctr, &seen));
    EXPECT(seen);
}

static void test_replay_rotationClearsSeen() {
    TEST("upsert: rotating the token clears the seen flag with the counter");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc);
    svc.updatePostDecryptV4(r1.token, 7, 0x0100007f, 5555);
    auto r2 = upsert(svc);

    CryptoKey key{};
    uint32_t ctr = 999;
    bool seen = true;
    EXPECT(svc.getDecryptInfo(r2.token, key, ctr, &seen));
    EXPECT_EQ(ctr, (uint32_t)0);
    EXPECT(!seen);
}

static void test_upsert_keyDeriverIsUsed() {
    TEST("upsert: injected KeyDeriver output becomes the session key");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(
        vigem, client, log,
        [](const uint8_t pairingKey[CRYPTO_KEY_SIZE], const uint8_t salt[SESSION_SALT_SIZE],
           uint32_t token, uint8_t out[CRYPTO_KEY_SIZE]) {
            for (int i = 0; i < CRYPTO_KEY_SIZE; i++) {
                out[i] = bits::lowByte(bits::u32(pairingKey[i]) ^ salt[i % 8] ^ (token & 0xFFU));
            }
        });

    auto r = upsert(svc);
    CryptoKey key{};
    uint32_t ctr = 0;
    EXPECT(svc.getDecryptInfo(r.token, key, ctr));
    CryptoKey expected{};
    for (size_t i = 0; i < expected.size(); i++) {
        expected[i] =
            bits::lowByte(bits::u32(TEST_KEY[i]) ^ r.sessionSalt[i % 8] ^ (r.token & 0xFFU));
    }
    EXPECT(key == expected);
    EXPECT(key != TEST_KEY);
}

static void test_upsert_defaultDeriverCopiesPairingKey() {
    TEST("upsert: without a deriver the pairing key is copied (test mode)");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    CryptoKey key{};
    uint32_t ctr = 0;
    EXPECT(svc.getDecryptInfo(r.token, key, ctr));
    EXPECT(key == TEST_KEY);
}

static void test_upsert_keyCopiedNotAliased() {
    TEST("upsert: pairing key is copied by value (caller buffer can die)");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    CryptoKey volatileKey = TEST_KEY;
    auto r = svc.upsertSession("dev1", "D", "1.1.1.1", volatileKey, {}, false);
    volatileKey.fill(0xEE);
    CryptoKey key{};
    uint32_t ctr = 0;
    EXPECT(svc.getDecryptInfo(r.token, key, ctr));
    EXPECT(key == TEST_KEY);
}

static void test_upsert_firstPlugCarriesFinalType() {
    TEST("upsert: DS4 descriptor plugs DS4 on the FIRST try (no Xbox-default phase)");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ(vigem.pluginDS4Calls, 1);
    EXPECT_EQ(vigem.pluginCalls, 0); // never plugged as Xbox
    EXPECT_EQ(vigem.unplugCalls, 0); // and never corrected via replug
    EXPECT_EQ((int)r.controllers.size(), 1);
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_PLAYSTATION);
}

static void test_upsert_convergeRemovesAbsentSlots() {
    TEST("upsert: slots absent from the desired set are unplugged");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0), makeDesc(1)});
    EXPECT_EQ(svc.totalActiveControllers(), 2);

    auto r = upsert(svc, {makeDesc(0)});
    EXPECT_EQ(svc.totalActiveControllers(), 1);
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT_EQ((int)r.controllers.size(), 1);
}

static void test_upsert_convergeToZeroKeepsSession() {
    TEST("upsert: converge to zero controllers keeps the session (user in menus)");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0)});
    auto r2 = upsert(svc, {});
    EXPECT_EQ(svc.totalActiveControllers(), 0);
    EXPECT_EQ(r2.connectionId, r1.connectionId);
    EXPECT(svc.isDeviceConnected("dev1"));
    // Bus idles closed once the last pad is gone.
    EXPECT(!vigem.busOpen);
}

static void test_upsert_addsNewSlots() {
    TEST("upsert: new descriptor indexes are plugged");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0)});
    auto r = upsert(svc, {makeDesc(0), makeDesc(2, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ(svc.totalActiveControllers(), 2);
    EXPECT_EQ(vigem.pluginDS4Calls, 1);
    EXPECT_EQ((int)r.controllers.size(), 2);
}

static void test_upsert_duplicateIdxLastWins() {
    TEST("upsert: duplicate ctrlIdx in one body: last write wins, one result");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX), makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ((int)r.controllers.size(), 1);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_PLAYSTATION);
    EXPECT_EQ(vigem.pluginDS4Calls, 1);
    EXPECT_EQ(vigem.pluginCalls, 0);
}

static void test_upsert_invalidTypeReported() {
    TEST("upsert: unknown type id → invalidType, nothing plugged");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, 99)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_ERR_INVALID_TYPE);
    EXPECT_EQ(vigem.pluginCalls + vigem.pluginDS4Calls, 0);
    EXPECT_EQ(svc.totalActiveControllers(), 0);
}

static void test_upsert_invalidIndexReported() {
    TEST("upsert: ctrlIdx >= 16 → invalidIndex, nothing plugged");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(16)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_ERR_INVALID_INDEX);
    EXPECT_EQ(vigem.pluginCalls + vigem.pluginDS4Calls, 0);
}

static void test_upsert_backendUnavailable() {
    TEST("upsert: bus won't open → backendUnavailable per controller, session still ok");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    vigem.ensureBusReturnVal = false;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    EXPECT(r.ok);
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_ERR_BACKEND_UNAVAIL);
    EXPECT(svc.isDeviceConnected("dev1"));
}

static void test_upsert_pluginFailReleasesSerial() {
    TEST("upsert: plug failure → pluginFailed, serial released");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    vigem.pluginReturnVal = false;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_ERR_PLUGIN_FAIL);
    EXPECT_EQ(svc.availableSlots(), 16);
}

static void test_upsert_noSlots() {
    TEST("upsert: 17th controller across sessions → noSlots");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    for (int i = 0; i < 16; i++) {
        svc.upsertSession("dev" + std::to_string(i), "D", "1.1.1.1", TEST_KEY, {makeDesc(0)},
                          false);
    }
    EXPECT_EQ(svc.availableSlots(), 0);
    auto r = svc.upsertSession("devX", "DX", "1.1.1.1", TEST_KEY, {makeDesc(0)}, false);
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_ERR_NO_SLOTS);
}

static void test_upsert_partialSuccess() {
    TEST("upsert: one good + one bad descriptor: per-controller results, no abort");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0), makeDesc(1, 99)});
    EXPECT(r.ok);
    EXPECT_EQ((int)r.controllers.size(), 2);
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r.controllers[1].result, (int)APPLY_ERR_INVALID_TYPE);
    EXPECT_EQ(svc.totalActiveControllers(), 1);
}

static void test_converge_typeFamilyChange_transactionalReplug() {
    TEST("converge: family change plugs NEW serial first, then retires the old");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX)});
    uint32_t oldSerial = vigem.pluggedSerials.back();

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_PLAYSTATION);
    EXPECT_EQ(vigem.pluginDS4Calls, 1);
    EXPECT_EQ(vigem.unplugCalls, 1);
    // The new target landed on a FRESH serial; the old was retired after.
    uint32_t newSerial = 0;
    {
        auto snap = svc.getConnectionsSnapshot();
        newSerial = snap.connections[0].controllers[0].serial;
    }
    EXPECT(newSerial != oldSerial);
    EXPECT_EQ(vigem.unpluggedSerials.back(), oldSerial);
    EXPECT_EQ(vigem.pluggedSerials.back(), newSerial);
}

static void test_converge_replugFailure_keepsOldPad() {
    TEST("converge: failed replug leaves the old pad untouched and reports replugFailed");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX)});
    uint32_t oldSerial = vigem.pluggedSerials.back();

    vigem.pluginReturnVal = false;
    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_ERR_REPLUG_FAIL);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_XBOX);
    EXPECT_EQ(vigem.unplugCalls, 0); // old pad untouched
    EXPECT_EQ(svc.totalActiveControllers(), 1);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT_EQ((int)snap.connections[0].controllers[0].controllerType, (int)CONTROLLER_TYPE_XBOX);
    EXPECT_EQ(snap.connections[0].controllers[0].serial, oldSerial);
    EXPECT(log.contains("Failed to replug"));
    // Retrying the switch is NOT a silent no-op: when the driver recovers,
    // the next converge succeeds.
    vigem.pluginReturnVal = true;
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ((int)r2.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r2.controllers[0].appliedType, (int)CONTROLLER_TYPE_PLAYSTATION);
}

static void test_converge_fullBus_fallsBackToUnplugFirst() {
    TEST("converge: 16/16 serials: family change falls back to unplug-first, same serial");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    std::vector<ControllerDescriptor> sixteen;
    sixteen.reserve(16);
    for (int i = 0; i < 16; i++) sixteen.push_back(makeDesc((uint8_t)i, CONTROLLER_TYPE_XBOX));
    upsert(svc, sixteen);
    EXPECT_EQ(svc.availableSlots(), 0);
    uint32_t serial0 = 0;
    {
        auto snap = svc.getConnectionsSnapshot();
        for (auto& c : snap.connections[0].controllers) {
            if (c.index == 0) serial0 = c.serial;
        }
    }

    sixteen[0] = makeDesc(0, CONTROLLER_TYPE_PLAYSTATION);
    auto r = upsert(svc, sixteen);
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ(vigem.unpluggedSerials.back(), serial0);
    EXPECT_EQ(vigem.pluggedSerials.back(), serial0); // same serial reused
    EXPECT_EQ(svc.totalActiveControllers(), 16);
}

static void test_converge_capsAndModeChange_noReplug() {
    TEST("converge: caps/touchpadMode change, same family → no replug, no epoch bump");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE, TOUCHPAD_MODE_OFF)});
    int plugsAfterFirst = vigem.pluginDS4Calls;
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION,
                                    bits::low16(bits::u32(CAP_RUMBLE) | CAP_MOTION | CAP_LIGHTBAR),
                                    TOUCHPAD_MODE_DS4)});
    EXPECT_EQ(vigem.pluginDS4Calls, plugsAfterFirst); // no replug
    EXPECT_EQ(vigem.unplugCalls, 0);
    EXPECT_EQ((int)r2.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ(r2.epoch, r1.epoch);
    auto view = svc.getSessionView(r2.connectionId, "dev1");
    EXPECT_EQ((int)view.controllers[0].touchpadMode, (int)TOUCHPAD_MODE_DS4);
    EXPECT_EQ((int)view.controllers[0].caps,
              (int)bits::low16(bits::u32(CAP_RUMBLE) | CAP_MOTION | CAP_LIGHTBAR));
}

static void test_converge_sameDescriptorIsNoOp() {
    TEST("converge: re-PUT of the identical descriptor set: no churn, same epoch");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0), makeDesc(1, CONTROLLER_TYPE_PLAYSTATION)});
    int plugs = vigem.pluginCalls + vigem.pluginDS4Calls;
    auto r2 = upsert(svc, {makeDesc(0), makeDesc(1, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ(vigem.pluginCalls + vigem.pluginDS4Calls, plugs);
    EXPECT_EQ(vigem.unplugCalls, 0);
    EXPECT_EQ(r2.epoch, r1.epoch);
}

// N-way controller-type coverage: the identity model plugs each family under
// its own materialization identity and gates motion/touchpad on the type.

static void test_upsert_dualSensePlugsWithDualSenseIdentity() {
    TEST("upsert: DualSense type plugs the DualSense identity; motion sink supported");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MOTION)});
    EXPECT_EQ((int)r.controllers.size(), 1);
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_DUALSENSE);
    uint32_t serial = vigem.pluggedSerials.back();
    EXPECT(vigem.identityFor(serial) == GamepadIdentity::DualSense);
    EXPECT(vigem.lastIdentity == GamepadIdentity::DualSense);
    EXPECT(r.controllers[0].motionSinkSupportedForType);
}

static void test_upsert_dualSenseEdgePlugsItsOwnIdentity() {
    TEST("upsert: a DualSense Edge plugs its own identity; motion sink and touchpad landed");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE_EDGE,
                                   CAP_MOTION | CAP_EXTENDED_BUTTONS, TOUCHPAD_MODE_DS4)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_DUALSENSE_EDGE);
    EXPECT(!vigem.pluggedSerials.empty());
    if (vigem.pluggedSerials.empty()) return;
    EXPECT(vigem.identityFor(vigem.pluggedSerials.back()) == GamepadIdentity::DualSenseEdge);
    EXPECT(r.controllers[0].motionSinkSupportedForType);
    TouchpadReport tr{};
    tr.finger0.active = true;
    EXPECT(svc.handleTouchpadData(r.token, 0, tr));
}

static void test_converge_dualSenseToEdgeReplugs() {
    TEST("converge: DualSense to DualSense Edge is an identity change, so it replugs");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE)});
    const uint32_t dualSenseSerial = vigem.pluggedSerials.back();
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE_EDGE)});
    EXPECT_EQ((int)r2.controllers[0].result, (int)APPLY_OK);
    EXPECT(r2.epoch != r1.epoch);
    const uint32_t edgeSerial = vigem.pluggedSerials.back();
    EXPECT(edgeSerial != dualSenseSerial);
    EXPECT(vigem.identityFor(edgeSerial) == GamepadIdentity::DualSenseEdge);
    EXPECT_EQ(vigem.unplugCalls, 1);
}

static void test_upsert_switchProPlugsMotionNoTouchpad() {
    TEST("upsert: Switch Pro plugs the SwitchPro identity; motion supported, touchpad not landed");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_SWITCHPRO, CAP_MOTION, TOUCHPAD_MODE_DS4)});
    EXPECT_EQ((int)r.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r.controllers[0].appliedType, (int)CONTROLLER_TYPE_SWITCHPRO);
    uint32_t serial = vigem.pluggedSerials.back();
    EXPECT(vigem.identityFor(serial) == GamepadIdentity::SwitchPro);
    EXPECT(r.controllers[0].motionSinkSupportedForType); // Switch Pro has an IMU
    EXPECT(!controllerTypeHasTouchpad(CONTROLLER_TYPE_SWITCHPRO));

    // A DS4-mode touchpad sample is offered to the backend but the SwitchPro
    // identity has no touchpad surface, so it isn't landed (still cached).
    TouchpadReport tr{};
    tr.finger0.active = true;
    EXPECT(!svc.handleTouchpadData(r.token, 0, tr));
    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].controllers[0].touchpadActive);
}

static void test_converge_identityChangeReplugs_capsOnlyDoesNot() {
    TEST("converge: DS4→DualSense replugs + bumps epoch; DS4 caps-only change does not");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    // Live DS4 (PlayStation) pad.
    auto r1 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE)});
    uint32_t ds4Serial = vigem.pluggedSerials.back();
    EXPECT(vigem.identityFor(ds4Serial) == GamepadIdentity::DS4);
    size_t plugsAfterFirst = vigem.pluggedSerials.size();

    // Caps-only change within the DS4 identity: converge in place, no replug/bump.
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE | CAP_MOTION)});
    EXPECT_EQ(vigem.pluggedSerials.size(), plugsAfterFirst);
    EXPECT_EQ(vigem.unplugCalls, 0);
    EXPECT_EQ(r2.epoch, r1.epoch);

    // DS4 → DualSense: identity changes → transactional replug onto a FRESH
    // serial + epoch bump; the old DS4 target is retired after.
    auto r3 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_RUMBLE | CAP_MOTION)});
    EXPECT_EQ((int)r3.controllers[0].result, (int)APPLY_OK);
    EXPECT_EQ((int)r3.controllers[0].appliedType, (int)CONTROLLER_TYPE_DUALSENSE);
    EXPECT(r3.epoch != r2.epoch);
    EXPECT_EQ(vigem.pluggedSerials.size(), plugsAfterFirst + 1);
    uint32_t dualSenseSerial = vigem.pluggedSerials.back();
    EXPECT(dualSenseSerial != ds4Serial);
    EXPECT(vigem.identityFor(dualSenseSerial) == GamepadIdentity::DualSense);
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT_EQ(vigem.unpluggedSerials.back(), ds4Serial);
}

static void test_apply_unsupportedIdentityRejectedPriorPadIntact() {
    TEST("apply: backend that can't materialize DualSense → invalidType, prior pad intact");
    MockViGem vigem;
    vigem.unsupportedIdentities.insert(GamepadIdentity::DualSense);
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    // A live DS4 pad (the DS4 identity IS supported).
    auto r1 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT_EQ((int)r1.controllers[0].result, (int)APPLY_OK);
    uint32_t ds4Serial = vigem.pluggedSerials.back();
    size_t plugsBefore = vigem.pluggedSerials.size();
    int unplugsBefore = vigem.unplugCalls;

    // Asking for DualSense on this backend fails per-controller and leaves the
    // existing pad untouched (no plug, no unplug, type/serial unchanged).
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE)});
    EXPECT_EQ((int)r2.controllers[0].result, (int)APPLY_ERR_INVALID_TYPE);
    EXPECT_EQ((int)r2.controllers[0].appliedType, (int)CONTROLLER_TYPE_PLAYSTATION);
    EXPECT_EQ(vigem.pluggedSerials.size(), plugsBefore);
    EXPECT_EQ(vigem.unplugCalls, unplugsBefore);
    EXPECT_EQ(svc.totalActiveControllers(), 1);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT_EQ((int)snap.connections[0].controllers[0].controllerType,
              (int)CONTROLLER_TYPE_PLAYSTATION);
    EXPECT_EQ(snap.connections[0].controllers[0].serial, ds4Serial);
    EXPECT(vigem.identityFor(ds4Serial) == GamepadIdentity::DS4);
}

static void test_epoch_bumpsOnTopologyChanges() {
    TEST("epoch: bumps on add/remove/replug, not on no-ops");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0)});
    auto r2 = upsert(svc, {makeDesc(0), makeDesc(1)}); // add → bump
    EXPECT(r2.epoch != r1.epoch);
    auto r3 = upsert(svc, {makeDesc(0)}); // remove → bump
    EXPECT(r3.epoch != r2.epoch);
    auto r4 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)}); // replug → bump
    EXPECT(r4.epoch != r3.epoch);
    auto r5 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)}); // identical → no bump
    EXPECT_EQ(r5.epoch, r4.epoch);
}

static void test_epoch_bumpsOnFailedReplug() {
    TEST("epoch: failed replug bumps so a lost PUT response still reconciles");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX)});
    vigem.pluginReturnVal = false;
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    EXPECT(r2.epoch != r1.epoch);
}

static void test_heartbeat_enrichedAck() {
    TEST("heartbeat: ack carries backend status + epoch + active bitmap");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0), makeDesc(2)});
    svc.handleHeartbeat(r.token);
    EXPECT_EQ(client.heartbeatAckCalls, 1);
    EXPECT(client.lastAckBackendAvailable);
    EXPECT_EQ((int)client.lastAckTotalControllers, 2);
    EXPECT_EQ(client.lastAckEpoch, r.epoch);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b101);
}

static void test_heartbeat_invalidTokenIsNoOp() {
    TEST("heartbeat: invalid token is a no-op");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    svc.handleHeartbeat(99999);
    EXPECT_EQ(client.heartbeatAckCalls, 0);
}

static void test_heartbeat_reflectsInvoluntaryLoss() {
    TEST("heartbeat: slot removed server-side shows up as epoch+bitmap change");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0), makeDesc(1)});
    svc.handleHeartbeat(r.token);
    uint16_t epochBefore = client.lastAckEpoch;
    uint16_t bitmapBefore = client.lastAckBitmap;

    // Standalone DELETE of slot 1 stands in for any server-side loss.
    uint16_t epochOut = 0;
    svc.removeController(r.connectionId, "dev1", 1, epochOut);
    svc.handleHeartbeat(r.token);
    EXPECT(client.lastAckEpoch != epochBefore);
    EXPECT(client.lastAckBitmap != bitmapBefore);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b1);
}

static void expectBusAck(SessionService& svc, const MockClient& client, const uint32_t token,
                         const bool open, const uint8_t active, const uint16_t bitmap) {
    const int previous = client.heartbeatAckCalls;
    svc.handleHeartbeat(token);
    EXPECT_EQ(client.heartbeatAckCalls, previous + 1);
    EXPECT_EQ(client.lastAckBackendAvailable, open);
    EXPECT_EQ(client.lastAckTotalControllers, active);
    EXPECT_EQ(client.lastAckBitmap, bitmap);
}

static void test_heartbeat_ackReflectsLazyIdleBusLifecycle() {
    TEST("heartbeat: an idle bus opens on first plug and closes on last unplug");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto session = upsert(svc, {});
    EXPECT(session.ok);
    EXPECT(!vigem.isBusOpen());
    EXPECT_EQ(vigem.ensureBusCalls, 0);
    expectBusAck(svc, client, session.token, false, 0, 0);

    ControllerApplyResult applied;
    uint16_t epoch = 0;
    EXPECT(svc.applyController(session.connectionId, "dev1", makeDesc(0), applied, epoch));
    EXPECT_EQ(applied.result, APPLY_OK);
    EXPECT(vigem.isBusOpen());
    expectBusAck(svc, client, session.token, true, 1, 0b1);

    EXPECT(svc.removeController(session.connectionId, "dev1", 0, epoch));
    EXPECT(!vigem.isBusOpen());
    EXPECT_EQ(vigem.closeBusCalls, 1);
    expectBusAck(svc, client, session.token, false, 0, 0);
}

static void test_heartbeat_closedBusWithActivePad() {
    TEST("heartbeat: a failed bus still reports the active controller");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto session = upsert(svc, {makeDesc(0)});
    EXPECT(session.ok);
    EXPECT(vigem.isBusOpen());
    vigem.busOpen = false;
    expectBusAck(svc, client, session.token, false, 1, 0b1);
}

static uint32_t serialOfPad(const SessionService& svc, size_t position) {
    return svc.getConnectionsSnapshot().connections[0].controllers[position].serial;
}

// Every serial in use, so the next plug takes whichever one comes free.
static std::vector<ControllerDescriptor> everyPad() {
    std::vector<ControllerDescriptor> pads;
    pads.reserve(MAX_BACKEND_CONTROLLERS);
    for (int i = 0; i < MAX_BACKEND_CONTROLLERS; i++) pads.push_back(makeDesc((uint8_t)i));
    return pads;
}

static void test_lostPad_nothingLostTakesNoLock() {
    TEST("lost pad: a tick with nothing lost asks the backend's cheap hint alone and takes no "
         "topology lock, so it never reads the lost list");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0)});
    for (int tick = 0; tick < 10; tick++) svc.recheckDrivers();
    EXPECT_EQ(vigem.lostReads, 0);
    vigem.lostSet.insert(serialOfPad(svc, 0));
    svc.recheckDrivers();
    EXPECT_EQ(vigem.lostReads, 1);
    EXPECT_EQ(vigem.unplugCalls, 1);
}

static void test_lostPad_isReadUnderTheTopologyLock() {
    TEST("lost pad: the backend's lost list is read under the topology lock, so a PUT that frees "
         "the lost serial and plugs a fresh pad on it waits, and the fresh pad is not vacated");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    std::vector<ControllerDescriptor> pads = everyPad();
    upsert(svc, pads);
    const auto last = (uint8_t)(MAX_BACKEND_CONTROLLERS - 1);
    const uint32_t lost = serialOfPad(svc, last);
    vigem.lostSet.insert(lost);
    std::vector<ControllerDescriptor> withoutIt(pads.begin(), pads.end() - 1);
    std::atomic<bool> putsDone{false};
    bool raced = false;
    std::thread puts;
    vigem.afterLostRead = [&] {
        if (raced) return;
        raced = true;
        puts = std::thread([&] {
            upsert(svc, withoutIt);
            upsert(svc, pads);
            putsDone = true;
        });
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!putsDone && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    svc.recheckDrivers();
    puts.join();
    EXPECT(putsDone);
    EXPECT_EQ(svc.totalActiveControllers(), MAX_BACKEND_CONTROLLERS);
    EXPECT_EQ(serialOfPad(svc, last), lost);
    EXPECT(vigem.isDevicePlugged(lost));
}

static void test_lostPad_isUnpluggedAndItsSlotVacated() {
    TEST("lost pad: a serial the backend has lost is unplugged and its slot vacated, so the "
         "heartbeat ack's epoch moves and its bit clears");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto r = upsert(svc, {makeDesc(0), makeDesc(1)});
    const uint32_t lost = serialOfPad(svc, 1);
    svc.handleHeartbeat(r.token);
    const uint16_t epochBefore = client.lastAckEpoch;
    vigem.lostSet.insert(lost);
    svc.recheckDrivers();
    svc.handleHeartbeat(r.token);
    EXPECT(client.lastAckEpoch != epochBefore);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b01);
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT(vigem.unpluggedSerials == std::vector<uint32_t>({lost}));
    EXPECT_EQ(svc.totalActiveControllers(), 1);
    EXPECT(log.contains("Controller #1 of TestDevice (" + r.connectionId +
                        ") lost its virtual device"));

    TEST("lost pad: frames for the vacated slot no longer reach the backend");
    const int submits = vigem.submitCalls;
    EXPECT(!svc.handleGamepadData(r.token, 1, InputReport{}));
    EXPECT_EQ(vigem.submitCalls, submits);
    EXPECT(svc.handleGamepadData(r.token, 0, InputReport{}));

    TEST("lost pad: it is vacated once; a later tick has nothing left to do");
    svc.recheckDrivers();
    EXPECT_EQ(vigem.unplugCalls, 1);

    TEST("lost pad: the client's re-PUT of the same desired set plugs a fresh controller in "
         "the slot");
    const auto again = upsert(svc, {makeDesc(0), makeDesc(1)});
    svc.handleHeartbeat(again.token);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b11);
    EXPECT_EQ((int)again.controllers[1].result, (int)APPLY_OK);
    EXPECT(serialOfPad(svc, 1) != lost);
}

static void test_lostPad_unconfirmedUnplugQuarantinesTheSerial() {
    TEST("lost pad: an unplug the backend cannot confirm quarantines the serial, as any other");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0)});
    const uint32_t lost = serialOfPad(svc, 0);
    vigem.unplugReturnVal = false;
    vigem.lostSet.insert(lost);
    svc.recheckDrivers();
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT(log.contains("Unplug of serial " + std::to_string(lost) + " unconfirmed"));
}

static void test_lostPad_aSerialNoSessionHoldsChangesNothing() {
    TEST("lost pad: a lost serial no session holds changes nothing");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto r = upsert(svc, {makeDesc(0)});
    svc.handleHeartbeat(r.token);
    const uint16_t epochBefore = client.lastAckEpoch;
    {
        std::lock_guard<std::mutex> lk(vigem.pluggedMtx);
        vigem.pluggedSet.insert(MAX_BACKEND_CONTROLLERS);
    }
    vigem.lostSet.insert(MAX_BACKEND_CONTROLLERS);
    svc.recheckDrivers();
    svc.handleHeartbeat(r.token);
    EXPECT_EQ(vigem.unplugCalls, 0);
    EXPECT_EQ(client.lastAckEpoch, epochBefore);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b1);
}

static void test_disabledPad_keepsItsSlotAndShowsDisabled() {
    TEST("disabled pad: a pad its host disabled keeps its slot and its bit, and the snapshot "
         "names it disabled");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto r = upsert(svc, {makeDesc(0)});
    const uint32_t serial = serialOfPad(svc, 0);
    svc.handleHeartbeat(r.token);
    const uint16_t epochBefore = client.lastAckEpoch;
    EXPECT(!svc.getConnectionsSnapshot().connections[0].controllers[0].hostDisabled.input);
    vigem.disabledSet.insert(serial);
    svc.recheckDrivers();
    svc.handleHeartbeat(r.token);
    EXPECT_EQ(vigem.unplugCalls, 0);
    EXPECT_EQ(client.lastAckEpoch, epochBefore);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b1);
    const auto ctrl = svc.getConnectionsSnapshot().connections[0].controllers[0];
    EXPECT(ctrl.hostDisabled.input);
    EXPECT(ctrl.pluggedIn);

    TEST("disabled pad: enabled again, the snapshot no longer names it disabled");
    vigem.disabledSet.clear();
    EXPECT(!svc.getConnectionsSnapshot().connections[0].controllers[0].hostDisabled.input);
}

static void test_applyController_standalone() {
    TEST("applyController: standalone descriptor upsert on a live session");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    ControllerApplyResult ar;
    uint16_t epoch = 0;
    EXPECT(svc.applyController(r.connectionId, "dev1", makeDesc(3, CONTROLLER_TYPE_PLAYSTATION), ar,
                               epoch));
    EXPECT_EQ((int)ar.result, (int)APPLY_OK);
    EXPECT_EQ(svc.totalActiveControllers(), 1);
    EXPECT(epoch != r.epoch);
}

static void test_applyController_scopedToOwner() {
    TEST("applyController: another device's connectionId is not found");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    ControllerApplyResult ar;
    uint16_t epoch = 0;
    EXPECT(!svc.applyController(r.connectionId, "devEvil", makeDesc(0), ar, epoch));
    EXPECT(!svc.applyController("conn_ffffffff", "dev1", makeDesc(0), ar, epoch));
}

static void test_removeController_slotOnly() {
    TEST("removeController: removes the SLOT; the session lives on");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    uint16_t epoch = 0;
    EXPECT(svc.removeController(r.connectionId, "dev1", 0, epoch));
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT_EQ(svc.totalActiveControllers(), 0);
    EXPECT(svc.isDeviceConnected("dev1"));
    EXPECT(epoch != r.epoch);
    // Idempotent: removing the now-empty slot still succeeds, epoch unchanged.
    uint16_t epoch2 = 0;
    EXPECT(svc.removeController(r.connectionId, "dev1", 0, epoch2));
    EXPECT_EQ(epoch2, epoch);
    EXPECT(!svc.removeController(r.connectionId, "devEvil", 0, epoch2));
}

static void test_sessionView_scopedAndComplete() {
    TEST("getSessionView: applied state, scoped to the owning device");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(1, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_MOUSE)},
               "dev1", "TestDevice", true);
    auto view = svc.getSessionView(r.connectionId, "dev1");
    EXPECT(view.found);
    EXPECT_EQ(view.connectionId, r.connectionId);
    EXPECT_EQ(view.epoch, r.epoch);
    EXPECT(view.mouseControlGranted);
    EXPECT_EQ((int)view.controllers.size(), 1);
    EXPECT_EQ((int)view.controllers[0].ctrlIdx, 1);
    EXPECT_EQ((int)view.controllers[0].appliedType, (int)CONTROLLER_TYPE_PLAYSTATION);
    EXPECT(view.controllers[0].motionSinkSupportedForType);

    EXPECT(!svc.getSessionView(r.connectionId, "devEvil").found);
    EXPECT(!svc.getSessionView("conn_nope", "dev1").found);
    // Admin scope (empty deviceId) sees any session.
    EXPECT(svc.getSessionView(r.connectionId, "").found);
}

static void test_mouseControl_grantedWhenSupported() {
    TEST("hostFeatures: mouseControl granted when requested and supported");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {}, "dev1", "D", true);
    EXPECT(r.mouseControlGranted);
    EXPECT(r.mouseControlDenyReason.empty());
}

static void test_mouseControl_deniedWhenUnsupported() {
    TEST("hostFeatures: mouseControl denied with notSupported on an inert backend");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    vigem.supportsRelativeMouseVal = false;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {}, "dev1", "D", true);
    EXPECT(!r.mouseControlGranted);
    EXPECT_EQ(r.mouseControlDenyReason, std::string(HOST_FEATURE_DENY_NOT_SUPPORTED));
}

static void test_mouseControl_notRequestedNotGranted() {
    TEST("hostFeatures: mouseControl not requested → not granted, no reason");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {}, "dev1", "D", false);
    EXPECT(!r.mouseControlGranted);
    EXPECT(r.mouseControlDenyReason.empty());
}

static void test_touchpad_mouseStreamDroppedWithoutGrant() {
    TEST("hostFeatures: mouse-mode touchpad stream is dropped without the grant");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D",
                    /*mouseControl=*/false);
    TouchpadReport tr{};
    tr.finger0.active = true;
    tr.finger0.x = 100;
    tr.finger0.y = 100;
    tr.eventTimeMs = 1000;
    EXPECT(!routeTouch(svc, r.token, 0, tr));
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 0);
    // Still cached for the debug pane.
    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].controllers[0].touchpadActive);
}

static void test_mouseControl_rePutWithoutRequestRevokes() {
    TEST("hostFeatures: grants are per-PUT: a re-PUT without the request revokes");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r1 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D",
                     /*mouseControl=*/true);
    EXPECT(r1.mouseControlGranted);
    TouchpadReport tr{};
    tr.finger0.active = true;
    tr.eventTimeMs = 1000;
    EXPECT(routeTouch(svc, r1.token, 0, tr));
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 1);

    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D",
                     /*mouseControl=*/false);
    EXPECT(!r2.mouseControlGranted);
    EXPECT(!svc.getSessionView(r2.connectionId, "dev1").mouseControlGranted);
    tr.eventTimeMs = 1004;
    EXPECT(!routeTouch(svc, r2.token, 0, tr)); // dropped, not routed
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 1);
}

static void test_serials_roundRobinAvoidsInstantReuse() {
    TEST("serials: a just-freed serial is not the next one allocated");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0)});
    uint32_t first = vigem.pluggedSerials.back();
    // Free it, then plug a fresh slot: the scan starts past the freed serial.
    upsert(svc, {});
    upsert(svc, {makeDesc(1)});
    uint32_t second = vigem.pluggedSerials.back();
    EXPECT(second != first);
}

static void test_serials_quarantineOnUnplugFailure() {
    TEST("serials: unconfirmed unplug quarantines the serial until the bus closes");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0)});
    EXPECT_EQ(svc.availableSlots(), 15);

    vigem.unplugReturnVal = false;
    // Keep a second pad alive so the bus doesn't idle-close (which would
    // legitimately clear the quarantine).
    upsert(svc, {makeDesc(1)}); // slot 0 removed (quarantined), slot 1 plugged
    EXPECT(log.contains("quarantined"));
    // 16 - 1 in use - 1 quarantined = 14.
    EXPECT_EQ(svc.availableSlots(), 14);

    // Quarantined serials are never reallocated: 14 free + the live pad fills
    // exactly 15 slots with zero noSlots failures.
    vigem.unplugReturnVal = true;
    std::vector<ControllerDescriptor> many;
    for (int i = 1; i <= 15; i++) many.push_back(makeDesc((uint8_t)i));
    auto r = upsert(svc, many);
    int noSlots = 0;
    for (auto& c : r.controllers) {
        if (c.result == APPLY_ERR_NO_SLOTS) noSlots++;
    }
    EXPECT_EQ(noSlots, 0);
    EXPECT_EQ(svc.availableSlots(), 0);

    // Closing the bus (idle) clears the quarantine.
    upsert(svc, {});
    EXPECT(!vigem.busOpen);
    EXPECT_EQ(svc.availableSlots(), 16);
}

static uint32_t serialOfSlot(SessionService& svc, uint8_t index);

static void test_serials_settledByTheBackendLeaveQuarantine() {
    TEST("serials: a serial whose unconfirmed unplug the backend has since seen through leaves "
         "quarantine, so helpers that die again and again do not shrink the pool while another "
         "pad keeps the bus open");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0)});
    for (int round = 0; round < 2 * MAX_BACKEND_CONTROLLERS; round++) {
        upsert(svc, {makeDesc(0), makeDesc(1)});
        const uint32_t dying = serialOfSlot(svc, 1);
        vigem.unplugReturnVal = false;
        upsert(svc, {makeDesc(0)});
        vigem.unplugReturnVal = true;
        vigem.settledSet.push_back({dying, "hidmaestro"});
    }
    const SessionUpsertResult last = upsert(svc, {makeDesc(0), makeDesc(1)});
    EXPECT(vigem.busOpen);
    EXPECT(last.controllers.size() == 2 && last.controllers[1].result == APPLY_OK);
    EXPECT(svc.availableSlots() >= MAX_BACKEND_CONTROLLERS - 3);
    EXPECT(log.contains("free again"));

    TEST("serials: a serial another backend quarantined stays quarantined when this one settles "
         "it, as when ViGEm reused a serial whose HIDMaestro unplug is confirmed late");
    upsert(svc, {makeDesc(0), makeDesc(1)});
    const uint32_t reused = serialOfSlot(svc, 1);
    vigem.serialBackend = "vigem";
    vigem.unplugReturnVal = false;
    upsert(svc, {makeDesc(0)});
    vigem.unplugReturnVal = true;
    const int before = svc.availableSlots();
    vigem.settledSet.push_back({reused, "hidmaestro"});
    upsert(svc, {makeDesc(0)});
    EXPECT_EQ(svc.availableSlots(), before);
    vigem.settledSet.push_back({reused, "vigem"});
    upsert(svc, {makeDesc(0)});
    EXPECT_EQ(svc.availableSlots(), before + 1);
    vigem.serialBackend = "hidmaestro";

    TEST("serials: a serial the backend settles that was never quarantined stays as it was");
    vigem.settledSet.push_back({serialOfSlot(svc, 0), "hidmaestro"});
    upsert(svc, {makeDesc(0), makeDesc(1)});
    EXPECT(serialOfSlot(svc, 0) != 0);
    EXPECT(vigem.settledCalls > 0);
}

static void test_closeById_kick_notifiesBeforeTeardown() {
    TEST("closeSessionById: kick sends close-notify BEFORE any unplug");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    bool notifiedBeforeUnplug = false;
    client.onSessionClose = [&] { notifiedBeforeUnplug = (vigem.unplugCalls == 0); };
    int removed = svc.closeSessionById(r.connectionId, "", CLOSE_REASON_KICKED, /*notify=*/true);
    EXPECT_EQ(removed, 1);
    EXPECT(notifiedBeforeUnplug);
    EXPECT_EQ((int)client.closeNotifies.back().second, (int)CLOSE_REASON_KICKED);
    EXPECT(!svc.isDeviceConnected("dev1"));
}

static void test_closeById_clientCloseNoNotify() {
    TEST("closeSessionById: client's own close sends no notify");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    int removed = svc.closeSessionById(r.connectionId, "dev1", CLOSE_REASON_REPLACED,
                                       /*notify=*/false);
    EXPECT_EQ(removed, 1);
    EXPECT_EQ(client.sessionCloseCalls, 0);
}

static void test_closeById_scopeAndNotFound() {
    TEST("closeSessionById: wrong owner or unknown id → -1");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    EXPECT_EQ(svc.closeSessionById(r.connectionId, "devEvil", CLOSE_REASON_KICKED, true), -1);
    EXPECT_EQ(svc.closeSessionById("conn_nope", "", CLOSE_REASON_KICKED, true), -1);
    EXPECT(svc.isDeviceConnected("dev1"));
}

static void test_closeForDevice_unpairClosesLiveSession() {
    TEST("closeSessionsForDevice: unpair closes the live session with reason=unpaired");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0)});
    bool notifiedBeforeUnplug = false;
    client.onSessionClose = [&] { notifiedBeforeUnplug = (vigem.unplugCalls == 0); };
    int closed = svc.closeSessionsForDevice("dev1", CLOSE_REASON_UNPAIRED);
    EXPECT_EQ(closed, 1);
    EXPECT(notifiedBeforeUnplug);
    EXPECT_EQ((int)client.closeNotifies.back().second, (int)CLOSE_REASON_UNPAIRED);
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT(!svc.isDeviceConnected("dev1"));
    EXPECT_EQ(svc.closeSessionsForDevice("dev1", CLOSE_REASON_UNPAIRED), 0);
}

static void test_closeAll_broadcastsShutdownFirst() {
    TEST("closeAllSessions: broadcasts close-notify(shutdown) before teardown");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    svc.upsertSession("d1", "D1", "1.1.1.1", TEST_KEY, {makeDesc(0)}, false);
    svc.upsertSession("d2", "D2", "1.1.1.2", TEST_KEY, {makeDesc(0)}, false);
    int unplugsWhenLastNotifyFired = -1;
    client.onSessionClose = [&] { unplugsWhenLastNotifyFired = vigem.unplugCalls; };
    svc.closeAllSessions();
    EXPECT_EQ(client.sessionCloseCalls, 2);
    EXPECT_EQ(unplugsWhenLastNotifyFired, 0); // every notify preceded every unplug
    for (auto& n : client.closeNotifies) { EXPECT_EQ((int)n.second, (int)CLOSE_REASON_SHUTDOWN); }
    EXPECT_EQ(svc.totalActiveControllers(), 0);
    EXPECT_EQ(svc.availableSlots(), 16);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT_EQ((int)snap.connections.size(), 0);
}

static void test_reap_honoursRestGraceWindow() {
    TEST("reap: a stale-but-in-grace session is NOT reaped (half-open protection)");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    // No packets ever arrived; lastPacketTime is way past the reap timeout,
    // but the REST-open grace is still in the future.
    svc.backdateForTest(r.token, /*lastPacketSecondsAgo=*/60, /*graceSecondsAgo=*/-60);
    EXPECT_EQ(svc.reapTimedOut(), 0);
    EXPECT(svc.isDeviceConnected("dev1"));
}

static void test_reap_firesAfterGraceExpires() {
    TEST("reap: grace lapsed + no packets → reaped, pads unplugged");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    svc.backdateForTest(r.token, 60, 1);
    EXPECT_EQ(svc.reapTimedOut(), 1);
    EXPECT(!svc.isDeviceConnected("dev1"));
    EXPECT_EQ(vigem.unplugCalls, 1);
    EXPECT_EQ(svc.availableSlots(), 16);
    EXPECT(log.contains("Reaper"));
}

static void test_reap_recentPacketsKeepAlive() {
    TEST("reap: fresh packets keep the session alive after grace");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    svc.backdateForTest(r.token, 60, 1);
    svc.updatePostDecryptV4(r.token, 1, 0x0100007f, 5555); // a packet lands
    EXPECT_EQ(svc.reapTimedOut(), 0);
    EXPECT(svc.isDeviceConnected("dev1"));
}

static void test_linkState_graceCountsAsActive() {
    TEST("linkState: in-grace session reads Active, not NotResponding");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    EXPECT(svc.linkStateForDevice("dev1") == DeviceLinkState::Active);
    // Stale but still in grace.
    svc.backdateForTest(r.token, 60, -60);
    EXPECT(svc.linkStateForDevice("dev1") == DeviceLinkState::Active);
    // Stale and out of grace.
    svc.backdateForTest(r.token, 60, 1);
    EXPECT(svc.linkStateForDevice("dev1") == DeviceLinkState::NotResponding);
    EXPECT(svc.linkStateForDevice("devUnknown") == DeviceLinkState::Paired);
}

static void test_snapshot_notRespondingState() {
    TEST("snapshot: stale post-grace connection tagged notResponding");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    svc.backdateForTest(r.token, 60, 1);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].linkState == DeviceLinkState::NotResponding);
}

static void test_snapshot_pluggedInFromAdapterTruth() {
    TEST("snapshot: pluggedIn reflects the adapter, not serialNo > 0");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0)});
    auto snap1 = svc.getConnectionsSnapshot();
    EXPECT(snap1.connections[0].controllers[0].pluggedIn);
    EXPECT(snap1.connections[0].controllers[0].serial > 0);

    // The target vanishes driver-side (zombie) while the serial stays held:
    // the dashboard must now say unplugged.
    vigem.pluggedSet.clear();
    auto snap2 = svc.getConnectionsSnapshot();
    EXPECT(!snap2.connections[0].controllers[0].pluggedIn);
    EXPECT(snap2.connections[0].controllers[0].serial > 0);
}

static void test_snapshot_carriesIdentityAndEpoch() {
    TEST("snapshot: carries connectionId, epoch, grants, per-controller mode");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, 0, TOUCHPAD_MODE_DS4)}, "dev1",
                    "TestDevice", true);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT_EQ(snap.connections[0].connectionId, r.connectionId);
    EXPECT_EQ(snap.connections[0].epoch, r.epoch);
    EXPECT(snap.connections[0].mouseControlGranted);
    EXPECT_EQ((int)snap.connections[0].controllers[0].touchpadMode, (int)TOUCHPAD_MODE_DS4);
    EXPECT_EQ(snap.connections[0].deviceName, std::string("TestDevice"));
}

// Data streams (unchanged plane, regression coverage).

static void test_gamepadData_routesByType() {
    TEST("gamepadData: XUSB for Xbox slots, DS4 for PlayStation slots");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX), makeDesc(1, CONTROLLER_TYPE_PLAYSTATION)});
    InputReport rpt{};
    rpt.pad.wButtons = 0x1234;
    EXPECT(svc.handleGamepadData(r.token, 0, rpt));
    EXPECT_EQ(vigem.submitCalls, 1);
    EXPECT_EQ(vigem.submitDS4Calls, 0);
    EXPECT(svc.handleGamepadData(r.token, 1, rpt));
    EXPECT_EQ(vigem.submitDS4Calls, 1);
    EXPECT_EQ(vigem.lastSubmittedReport.wButtons, (uint16_t)0x1234);
}

static void test_gamepadData_guards() {
    TEST("gamepadData: invalid token / inactive slot / out-of-range idx");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    const InputReport rpt{};
    EXPECT(!svc.handleGamepadData(99999, 0, rpt));
    EXPECT(!svc.handleGamepadData(r.token, 0, rpt));
    EXPECT(!svc.handleGamepadData(r.token, 20, rpt));
}

static void test_fusedHotPath() {
    TEST("handleGamepadDataAndUpdate: fused path updates counter+addr and submits");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    InputReport rpt{};
    rpt.pad.sThumbLX = 7777;
    EXPECT(svc.handleGamepadDataAndUpdate(r.token, 5, 0x0100007f, 4242, 0, rpt));
    svc.handleHeartbeat(r.token);
    EXPECT_EQ(client.lastAckAddr, packClientAddr(0x0100007f, 4242));
    CryptoKey key{};
    uint32_t ctr = 0;
    svc.getDecryptInfo(r.token, key, ctr);
    EXPECT_EQ(ctr, (uint32_t)5);
    EXPECT_EQ(vigem.lastSubmittedReport.sThumbLX, (int16_t)7777);
}

static void test_gamepadData_carriesExtendedButtons() {
    TEST("gamepadData: both entry points hand the backend the extended buttons");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    InputReport rpt{};
    rpt.extButtons = EXT_BUTTON_RIGHT_PADDLE1 | EXT_BUTTON_LEFT_PADDLE2;
    EXPECT(svc.handleGamepadData(r.token, 0, rpt));
    EXPECT_EQ(vigem.lastSubmittedExtButtons, EXT_BUTTON_RIGHT_PADDLE1 | EXT_BUTTON_LEFT_PADDLE2);
    rpt.extButtons = EXT_BUTTON_MISC1;
    EXPECT(svc.handleGamepadDataAndUpdate(r.token, 1, 0x0100007f, 4242, 0, rpt));
    EXPECT_EQ(vigem.lastSubmittedExtButtons, EXT_BUTTON_MISC1);
    rpt.extButtons = 0;
    EXPECT(svc.handleGamepadDataAndUpdate(r.token, 2, 0x0100007f, 4242, 0, rpt));
    EXPECT_EQ(vigem.lastSubmittedExtButtons, 0u);
}

static void test_fusedHotPath_guards() {
    TEST("handleGamepadDataAndUpdate: guards mirror the unfused path");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc);
    const InputReport rpt{};
    EXPECT(!svc.handleGamepadDataAndUpdate(99999, 1, 0x0100007f, 1, 0, rpt));
    // Inactive controller: the packet still refreshes counter/addr (it
    // authenticated), only the submit is refused.
    EXPECT(!svc.handleGamepadDataAndUpdate(r.token, 7, 0x0100007f, 1, 0, rpt));
    svc.handleHeartbeat(r.token);
    EXPECT_EQ(client.lastAckAddr, packClientAddr(0x0100007f, 1));
    CryptoKey key{};
    uint32_t ctr = 0;
    svc.getDecryptInfo(r.token, key, ctr);
    EXPECT_EQ(ctr, (uint32_t)7);
    EXPECT(!svc.handleGamepadDataAndUpdate(r.token, 8, 0x0100007f, 1, 20, rpt));
}

static void test_motionData_cachedAndForwarded() {
    TEST("motion: cached for UI and forwarded to the backend sink");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION)});
    MotionReport m{};
    m.gyroX = 123;
    EXPECT(svc.handleMotionData(r.token, 0, m));
    EXPECT_EQ(vigem.submitMotionCalls, 1);
    EXPECT_EQ(vigem.lastMotion.gyroX, (int16_t)123);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].controllers[0].motionActive);
    EXPECT(snap.connections[0].controllers[0].motionSink);
}

static void test_motionData_acceptedWithoutCapAndCachedOnDecline() {
    TEST("motion: best-effort: accepted without CAP_MOTION, cached when backend declines");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)}); // no CAP_MOTION advertised
    vigem.submitMotionReturnVal = false;
    MotionReport m{};
    EXPECT(!svc.handleMotionData(r.token, 0, m)); // false = not delivered, not an error
    EXPECT_EQ(vigem.submitMotionCalls, 1);        // still offered to the backend
    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].controllers[0].motionActive);
    EXPECT(!snap.connections[0].controllers[0].motionSink);
}

static void test_battery_validation() {
    TEST("battery: valid levels cached, malformed rejected");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0)});
    BatteryReport b{};
    b.level = 80;
    b.status = BATTERY_STATUS_CHARGING;
    EXPECT(svc.handleBatteryUpdate(r.token, 0, b));
    EXPECT_EQ(vigem.submitBatteryCalls, 1);

    b.level = 150; // 101..254 is malformed
    EXPECT(!svc.handleBatteryUpdate(r.token, 0, b));
    b.level = BATTERY_LEVEL_UNKNOWN;
    b.status = BATTERY_STATUS_COUNT; // out of range
    EXPECT(!svc.handleBatteryUpdate(r.token, 0, b));
    b.status = BATTERY_STATUS_FULL;
    EXPECT(svc.handleBatteryUpdate(r.token, 0, b)); // unknown level sentinel is valid

    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].controllers[0].batteryKnown);
}

static void test_touchpad_ds4ModeRoutesToPad() {
    TEST("touchpad: DS4 mode routes to submitTouchpad");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, 0, TOUCHPAD_MODE_DS4)});
    TouchpadReport tr{};
    tr.finger0.active = true;
    EXPECT(svc.handleTouchpadData(r.token, 0, tr));
    EXPECT_EQ(vigem.submitTouchpadCalls, 1);
}

static void test_touchpad_offModeCachesOnly() {
    TEST("touchpad: OFF mode caches but routes nowhere");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_OFF)});
    TouchpadReport tr{};
    tr.finger0.active = true;
    EXPECT(!svc.handleTouchpadData(r.token, 0, tr));
    EXPECT_EQ(vigem.submitTouchpadCalls, 0);
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 0);
    auto snap = svc.getConnectionsSnapshot();
    EXPECT(snap.connections[0].controllers[0].touchpadActive);
}

static TouchpadReport mkTouch(bool f0, uint8_t id, int16_t x, int16_t y, uint32_t timeMs,
                              bool button = false) {
    TouchpadReport tr{};
    tr.finger0.active = f0;
    tr.finger0.trackingId = id;
    tr.finger0.x = x;
    tr.finger0.y = y;
    tr.buttonPressed = button;
    tr.eventTimeMs = timeMs;
    return tr;
}

static void test_touchpad_mouseMode_deltaAndAnchoring() {
    TEST("touchpad: mouse mode: continuous delta, re-anchor on new contact");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D",
                    /*mouseControl=*/true);

    // First sample: no previous frame → no motion, but injected (anchored).
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000)));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);

    // Second sample, same trackingId, dt at the reference spacing → motion.
    EXPECT(routeTouch(svc, r.token, 0,
                      mkTouch(true, 1, 1000, 500, 1000 + TOUCHPAD_MOUSE_REFERENCE_MS)));
    EXPECT(vigem.lastMouseDx > 0);
    EXPECT(vigem.lastMouseDy > 0);

    // New trackingId (finger lifted, survivor compacted) → re-anchor, no jump.
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 2, -5000, -5000, 1012)));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);
}

static void test_touchpad_mouseMode_dtScaling() {
    TEST("touchpad: mouse mode: doubled dt halves the emitted delta");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000));
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 4000, 0, 1000 + TOUCHPAD_MOUSE_REFERENCE_MS));
    int dxReference = vigem.lastMouseDx;

    // Same spatial step, twice the dt → roughly half the cursor delta.
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 8000, 0, 1000 + 3 * TOUCHPAD_MOUSE_REFERENCE_MS));
    int dxDoubleDt = vigem.lastMouseDx;
    EXPECT(dxReference > 0);
    EXPECT(dxDoubleDt > 0);
    EXPECT(dxDoubleDt < dxReference);
}

static void test_touchpad_mouseMode_duplicateTimestampNoMotion() {
    TEST("touchpad: mouse mode: dt <= 0 (resend) emits no motion");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000));
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 9000, 9000, 1000)); // same eventTime
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);
}

static void test_touchpad_mouseMode_gapReanchors() {
    TEST("touchpad: mouse mode: dt gap > max re-anchors instead of flinging");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000));
    routeTouch(svc, r.token, 0,
               mkTouch(true, 1, 8000, 8000, 1000 + TOUCHPAD_MOUSE_MAX_GAP_MS + 50));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);
}

static void test_touchpad_mouseMode_buttonLevel() {
    TEST("touchpad: mouse mode forwards the button level");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000, /*button=*/true));
    EXPECT(vigem.lastMouseButton);
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1004, /*button=*/false));
    EXPECT(!vigem.lastMouseButton);
}

static void test_touchpad_mouseMode_clickWithoutTouch() {
    TEST("touchpad: mouse mode: clicky button with no finger contact still forwards");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(false, 0, 0, 0, 1000, /*button=*/true)));
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 1);
    EXPECT(vigem.lastMouseButton);
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);
}

static void test_touchpad_mouseMode_extendedButtonsAndWheel() {
    TEST("touchpad: mouse mode forwards right/middle levels and the wheel event");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    TouchpadReport tr = mkTouch(false, 0, 0, 0, 1000);
    tr.rightPressed = true;
    tr.middlePressed = true;
    tr.scrollV = 240;
    EXPECT(routeTouch(svc, r.token, 0, tr));
    EXPECT(!vigem.lastMouseButton);
    EXPECT(vigem.lastMouseRight);
    EXPECT(vigem.lastMouseMiddle);
    EXPECT_EQ(vigem.lastMouseWheel, 240);

    TouchpadReport up = mkTouch(false, 0, 0, 0, 1004);
    EXPECT(routeTouch(svc, r.token, 0, up));
    EXPECT(!vigem.lastMouseRight);
    EXPECT(!vigem.lastMouseMiddle);
    EXPECT_EQ(vigem.lastMouseWheel, 0);
}

static void test_touchpad_mouseMode_wheelDuplicateSuppressed() {
    TEST("touchpad: mouse mode: a duplicated frame must not scroll twice");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    TouchpadReport tr = mkTouch(false, 0, 0, 0, 1000);
    tr.scrollV = 120;
    EXPECT(routeTouch(svc, r.token, 0, tr));
    EXPECT_EQ(vigem.lastMouseWheel, 120);
    // Byte-identical UDP duplicate: same eventTimeMs, same scroll. Neutralized.
    EXPECT(routeTouch(svc, r.token, 0, tr));
    EXPECT_EQ(vigem.lastMouseWheel, 0);
    // A fresh frame with a newer stamp scrolls again.
    TouchpadReport next = mkTouch(false, 0, 0, 0, 1008);
    next.scrollV = -120;
    EXPECT(routeTouch(svc, r.token, 0, next));
    EXPECT_EQ(vigem.lastMouseWheel, -120);
}

static void test_touchpad_mouseMode_subPixelRemainder() {
    TEST("touchpad: mouse mode: sub-pixel remainder accumulates; resends keep it; gaps drop it");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    // 10 wire units / 4 ms ≈ 0.42 px per sample: truncation alone would never
    // move the cursor; the carried remainder must cross 1 px on the 3rd step.
    const uint32_t dt = TOUCHPAD_MOUSE_REFERENCE_MS;
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000)); // anchor
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 10, -10, 1000 + dt));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 20, -20, 1000 + 2 * dt));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    // A dt <= 0 resend emits no motion but must NOT drop the remainder…
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 20, -20, 1000 + 2 * dt));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    // …so the next real step crosses ±1 px (0.42 × 3 ≈ 1.26).
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 30, -30, 1000 + 3 * dt));
    EXPECT_EQ(vigem.lastMouseDx, 1);
    EXPECT_EQ(vigem.lastMouseDy, -1);

    // A MAX_GAP re-anchor DOES drop the remainder: grow it to ~0.68, gap, then
    // step; from a clean slate the step stays sub-pixel (0.42), but a wrongly
    // kept remainder would cross 1 px (1.10).
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 40, -40, 1000 + 4 * dt));
    EXPECT_EQ(vigem.lastMouseDx, 0); // remainder now ≈ 0.68
    const uint32_t tGap = 1000 + 4 * dt + TOUCHPAD_MOUSE_MAX_GAP_MS + 1;
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 50, -50, tGap));
    EXPECT_EQ(vigem.lastMouseDx, 0); // re-anchored
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 60, -60, tGap + dt));
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);
}

static void test_replug_resetsStreamCaches() {
    TEST("replug: type change clears cached stream state (no phantom samples)");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION)});
    MotionReport m{};
    m.gyroX = 5;
    svc.handleMotionData(r.token, 0, m);
    BatteryReport b{};
    b.level = 50;
    b.status = BATTERY_STATUS_DISCHARGING;
    svc.handleBatteryUpdate(r.token, 0, b);
    {
        auto snap = svc.getConnectionsSnapshot();
        EXPECT(snap.connections[0].controllers[0].motionActive);
        EXPECT(snap.connections[0].controllers[0].batteryKnown);
    }
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_MOTION)});
    {
        auto snap = svc.getConnectionsSnapshot();
        EXPECT(!snap.connections[0].controllers[0].motionActive);
        EXPECT(!snap.connections[0].controllers[0].batteryKnown);
    }
}

using PadInfo = SessionService::ConnectionSnapshot::CtrlInfo;

static bool snapshotPad(SessionService& svc, const std::string& deviceId, uint8_t index,
                        PadInfo& out) {
    for (const auto& conn : svc.getConnectionsSnapshot().connections) {
        if (conn.deviceId != deviceId) continue;
        for (const auto& ctrl : conn.controllers) {
            if (ctrl.index != index) continue;
            out = ctrl;
            return true;
        }
    }
    return false;
}

static void expectNoStreamState(const PadInfo& info) {
    EXPECT(!info.motionActive);
    EXPECT(!info.motionSink);
    EXPECT(!info.batteryKnown);
    EXPECT(!info.touchpadActive);
    EXPECT_EQ(info.motion.gyroX, (int16_t)0);
    EXPECT_EQ(info.motion.accelZ, (int16_t)0);
    EXPECT_EQ(info.touchpad.finger0.x, (int16_t)0);
    EXPECT_EQ(info.touchpad.finger0.y, (int16_t)0);
}

struct StreamSamples {
    MotionReport motion{};
    BatteryReport battery{};
    TouchpadReport touchpad{};

    explicit StreamSamples(int16_t seed) {
        motion.gyroX = seed;
        motion.accelZ = static_cast<int16_t>(-seed);
        battery.level = static_cast<uint8_t>(seed % 100);
        battery.status = BATTERY_STATUS_CHARGING;
        touchpad.finger0.active = true;
        touchpad.finger0.trackingId = 3;
        touchpad.finger0.x = static_cast<int16_t>(seed * 2);
        touchpad.finger0.y = static_cast<int16_t>(-seed * 2);
        touchpad.eventTimeMs = 1000;
    }

    void send(SessionService& svc, uint32_t token, uint8_t index) const {
        svc.handleMotionData(token, index, motion);
        svc.handleBatteryUpdate(token, index, battery);
        svc.handleTouchpadData(token, index, touchpad);
    }

    void expectIn(const PadInfo& info) const {
        EXPECT(info.motionActive);
        EXPECT_EQ(info.motion.gyroX, motion.gyroX);
        EXPECT_EQ(info.motion.accelZ, motion.accelZ);
        EXPECT(info.batteryKnown);
        EXPECT_EQ((int)info.batteryLevel, (int)battery.level);
        EXPECT_EQ((int)info.batteryStatus, (int)battery.status);
        EXPECT(info.touchpadActive);
        EXPECT_EQ(info.touchpad.finger0.x, touchpad.finger0.x);
        EXPECT_EQ(info.touchpad.finger0.y, touchpad.finger0.y);
    }
};

static void test_streamCaches_followThePadThroughReplug() {
    TEST("stream caches: the snapshot shows the motion, battery and touchpad values its pad sent");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const ControllerDescriptor ds4 =
        makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4);
    auto r = upsert(svc, {ds4});
    const StreamSamples first(321);
    first.send(svc, r.token, 0);
    PadInfo info{};
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    first.expectIn(info);
    EXPECT(info.motionSink);

    TEST("stream caches: a replugged pad starts with none of the old pad's values");
    const uint32_t oldSerial = info.serial;
    auto replugged =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MOTION, TOUCHPAD_MODE_DS4)});
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    EXPECT(info.serial != oldSerial);
    expectNoStreamState(info);
    MotionReport next{};
    next.gyroX = 9;
    EXPECT(svc.handleMotionData(replugged.token, 0, next));
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    EXPECT(info.motionActive);
    EXPECT_EQ(info.motion.gyroX, (int16_t)9);
    EXPECT(!info.batteryKnown);
    EXPECT(!info.touchpadActive);

    TEST("stream caches: a pad removed and added back at its index starts empty");
    const StreamSamples second(77);
    second.send(svc, replugged.token, 0);
    upsert(svc, {});
    auto readded = upsert(svc, {ds4});
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    expectNoStreamState(info);
    second.send(svc, readded.token, 0);
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    second.expectIn(info);

    TEST("stream caches: a serial that moves to another session carries nothing over");
    const uint32_t movingSerial = info.serial;
    upsert(svc, {});
    std::vector<ControllerDescriptor> everySerial;
    everySerial.reserve(MAX_BACKEND_CONTROLLERS);
    for (uint8_t idx = 0; idx < MAX_BACKEND_CONTROLLERS; idx++) {
        everySerial.push_back(
            makeDesc(idx, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4));
    }
    upsert(svc, everySerial, "devB", "B");
    int checked = 0;
    for (uint8_t idx = 0; idx < MAX_BACKEND_CONTROLLERS; idx++) {
        PadInfo other{};
        EXPECT(snapshotPad(svc, "devB", idx, other));
        expectNoStreamState(other);
        if (other.serial == movingSerial) checked++;
    }
    EXPECT_EQ(checked, 1);
}

static void test_streamCaches_survivePadUpdatesTheyDoNotDependOn() {
    TEST("stream caches: a caps change keeps every cached value");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4)});
    const StreamSamples samples(55);
    samples.send(svc, r.token, 0);
    PadInfo before{};
    EXPECT(snapshotPad(svc, "dev1", 0, before));
    ControllerApplyResult applied;
    uint16_t epoch = 0;
    EXPECT(svc.applyController(
        r.connectionId, "dev1",
        makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION | CAP_LIGHTBAR, TOUCHPAD_MODE_DS4),
        applied, epoch));
    PadInfo info{};
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    EXPECT_EQ(info.serial, before.serial);
    samples.expectIn(info);

    TEST("stream caches: a touchpad mode change starts the touchpad over and keeps the rest");
    EXPECT(svc.applyController(
        r.connectionId, "dev1",
        makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION | CAP_LIGHTBAR, TOUCHPAD_MODE_OFF),
        applied, epoch));
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    EXPECT_EQ(info.serial, before.serial);
    EXPECT(info.motionActive);
    EXPECT_EQ(info.motion.gyroX, samples.motion.gyroX);
    EXPECT(info.batteryKnown);
    EXPECT(!info.touchpadActive);

    TEST("stream caches: a re-PUT keeps motion and battery and starts the touchpad over");
    samples.send(svc, r.token, 0);
    auto rotated = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION | CAP_LIGHTBAR,
                                         TOUCHPAD_MODE_OFF)});
    EXPECT(rotated.token != r.token);
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    EXPECT_EQ(info.serial, before.serial);
    EXPECT(info.motionActive);
    EXPECT(info.batteryKnown);
    EXPECT(!info.touchpadActive);
}

static void test_rumble_forwardsAndCoalesces() {
    TEST("rumble: backend event forwarded once, identical repeats coalesced");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    uint32_t serial = vigem.pluggedSerials.back();
    RumbleReport rr{};
    rr.strongMagnitude = 30000;
    rr.weakMagnitude = 10000;
    vigem.fireRumble(serial, rr);
    EXPECT_EQ(client.rumbleCalls, 1);
    EXPECT_EQ(client.lastRumbleConnToken, r.token);
    EXPECT_EQ(client.lastRumble.durationMs, (uint16_t)500); // stamped
    vigem.fireRumble(serial, rr);                           // identical → coalesced
    EXPECT_EQ(client.rumbleCalls, 1);
    rr.strongMagnitude = 0;
    rr.weakMagnitude = 0;
    vigem.fireRumble(serial, rr); // change → forwarded
    EXPECT_EQ(client.rumbleCalls, 2);
    vigem.fireRumble(9999, rr); // stray serial → dropped
    EXPECT_EQ(client.rumbleCalls, 2);
}

static void test_lightbar_gatedOnCap() {
    TEST("lightbar: forwarded only to CAP_LIGHTBAR senders, always cached");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_LIGHTBAR),
                 makeDesc(1, CONTROLLER_TYPE_PLAYSTATION, 0)});
    uint32_t serial0 = 0, serial1 = 0;
    {
        auto snap = svc.getConnectionsSnapshot();
        for (auto& c : snap.connections[0].controllers) {
            if (c.index == 0) serial0 = c.serial;
            if (c.index == 1) serial1 = c.serial;
        }
    }
    vigem.fireLightbar(serial0, 10, 20, 30);
    EXPECT_EQ(client.lightbarCalls, 1);
    EXPECT_EQ((int)client.lastLightbarR, 10);
    vigem.fireLightbar(serial0, 10, 20, 30); // identical → coalesced
    EXPECT_EQ(client.lightbarCalls, 1);
    vigem.fireLightbar(serial1, 1, 2, 3); // no cap → cached, not sent
    EXPECT_EQ(client.lightbarCalls, 1);
    auto snap = svc.getConnectionsSnapshot();
    for (auto& c : snap.connections[0].controllers) {
        if (c.index == 1) {
            EXPECT(c.lightbarKnown);
            EXPECT_EQ((int)c.lightbarR, 1);
        }
    }
}

static TriggerEffectsReport makeTriggerEffects(uint8_t leftMode, uint8_t rightMode) {
    TriggerEffectsReport t{};
    t.left[0] = leftMode;
    t.left[1] = 0x11;
    t.left[10] = 0xAA;
    t.right[0] = rightMode;
    t.right[1] = 0x22;
    t.right[10] = 0xBB;
    return t;
}

static void test_triggerEffects_gatedOnCap() {
    TEST("trigger effects: forwarded only to CAP_TRIGGER_EFFECTS senders, coalesced");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    EXPECT_EQ(vigem.setTriggerEffectsCallbackCalls, 1);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_TRIGGER_EFFECTS),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, 0)});
    uint32_t serial0 = 0, serial1 = 0;
    {
        auto snap = svc.getConnectionsSnapshot();
        for (auto& c : snap.connections[0].controllers) {
            if (c.index == 0) serial0 = c.serial;
            if (c.index == 1) serial1 = c.serial;
        }
    }
    const TriggerEffectsReport fx = makeTriggerEffects(0x21, 0x26);
    vigem.fireTriggerEffects(serial0, fx);
    EXPECT_EQ(client.triggerEffectsCalls, 1);
    EXPECT_EQ((int)client.lastTriggerEffectsCtrlIdx, 0);
    EXPECT((client.lastTriggerEffects == fx));
    vigem.fireTriggerEffects(serial0, fx); // identical → coalesced
    EXPECT_EQ(client.triggerEffectsCalls, 1);
    TriggerEffectsReport fx2 = fx;
    fx2.right[0] = 0x01; // one changed byte → forwarded
    vigem.fireTriggerEffects(serial0, fx2);
    EXPECT_EQ(client.triggerEffectsCalls, 2);
    vigem.fireTriggerEffects(serial1, fx); // no cap → dropped from the wire
    EXPECT_EQ(client.triggerEffectsCalls, 2);
    vigem.fireTriggerEffects(9999, fx); // stray serial → dropped
    EXPECT_EQ(client.triggerEffectsCalls, 2);
}

static void test_playerLeds_gatedOnCap() {
    TEST("player LEDs: forwarded only to CAP_PLAYER_LEDS senders, coalesced");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    EXPECT_EQ(vigem.setPlayerLedsCallbackCalls, 1);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_PLAYER_LEDS),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, 0)});
    uint32_t serial0 = 0, serial1 = 0;
    {
        auto snap = svc.getConnectionsSnapshot();
        for (auto& c : snap.connections[0].controllers) {
            if (c.index == 0) serial0 = c.serial;
            if (c.index == 1) serial1 = c.serial;
        }
    }
    vigem.firePlayerLeds(serial0, 0x01);
    EXPECT_EQ(client.playerLedsCalls, 1);
    EXPECT_EQ((int)client.lastPlayerLeds, 0x01);
    vigem.firePlayerLeds(serial0, 0x01); // identical → coalesced
    EXPECT_EQ(client.playerLedsCalls, 1);
    vigem.firePlayerLeds(serial0, 0x03);
    EXPECT_EQ(client.playerLedsCalls, 2);
    EXPECT_EQ((int)client.lastPlayerLeds, 0x03);
    vigem.firePlayerLeds(serial1, 0x01); // no cap → dropped
    EXPECT_EQ(client.playerLedsCalls, 2);
    vigem.firePlayerLeds(9999, 0x01); // stray serial → dropped
    EXPECT_EQ(client.playerLedsCalls, 2);
}

// ---- controller audio ------------------------------------------------------

// An Opus-shaped payload. SAT-1's gates never look inside a packet, so only
// the length is load-bearing here.
static std::vector<uint8_t> opusFrame(size_t bytes) {
    std::vector<uint8_t> frame(bytes, 0x5A); // a count of copies, not a two-byte list
    return frame;
}

// Serials of the slots this connection plugged, by controller index.
static uint32_t serialOfSlot(SessionService& svc, uint8_t index) {
    auto snap = svc.getConnectionsSnapshot();
    if (snap.connections.empty()) return 0;
    for (auto& c : snap.connections[0].controllers) {
        if (c.index == index) return c.serial;
    }
    return 0;
}

static bool finishesWhileServiceLockHeld(SessionService& svc, MockClient& client,
                                         const std::function<void()>& work) {
    const auto holder = upsert(svc, {}, "lock-holder", "Holder");
    std::atomic<bool> done{false};
    bool finishedUnderLock = false;
    std::thread worker;
    client.onSessionClose = [&] {
        worker = std::thread([&] {
            work();
            done.store(true);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!done.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        finishedUnderLock = done.load();
    };
    svc.closeSessionById(holder.connectionId, "", CLOSE_REASON_KICKED, true);
    client.onSessionClose = nullptr;
    if (worker.joinable()) worker.join();
    return finishedUnderLock;
}

static void expectPublishedAckMatchesTheColdState(SessionService& svc, MockClient& client,
                                                  uint32_t token, const std::string& after) {
    TEST("heartbeat: the ack built from published state matches the cold state after " + after);
    const int before = client.heartbeatAckCalls;
    svc.handleHeartbeat(token);
    const SessionService::HeartbeatAckView cold = svc.coldHeartbeatAckForTest(token);
    EXPECT(cold.found);
    EXPECT_EQ(client.heartbeatAckCalls, before + 1);
    EXPECT_EQ(client.lastAckToken, token);
    EXPECT_EQ(client.lastAckBackendAvailable, cold.backendAvailable);
    EXPECT_EQ((int)client.lastAckTotalControllers, (int)cold.totalActiveControllers);
    EXPECT_EQ(client.lastAckEpoch, cold.epoch);
    EXPECT_EQ(client.lastAckBitmap, cold.activeBitmap);
}

static void test_heartbeat_publishedAckFollowsEveryTopologyChange() {
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto a = upsert(svc, {makeDesc(0), makeDesc(2)});
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "the first PUT");
    ControllerApplyResult applied;
    uint16_t epoch = 0;
    EXPECT(svc.applyController(a.connectionId, "dev1", makeDesc(5, CONTROLLER_TYPE_PLAYSTATION),
                               applied, epoch));
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "a controller added on its own");
    EXPECT(svc.removeController(a.connectionId, "dev1", 2, epoch));
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "a controller removed on its own");
    a = upsert(svc,
               {makeDesc(0, CONTROLLER_TYPE_DUALSENSE), makeDesc(5, CONTROLLER_TYPE_PLAYSTATION)});
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "a replug and a new key");
    vigem.pluginReturnVal = false;
    a = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX), makeDesc(5, CONTROLLER_TYPE_PLAYSTATION)});
    vigem.pluginReturnVal = true;
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "a failed replug");
    EXPECT(svc.applyController(
        a.connectionId, "dev1",
        makeDesc(5, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4), applied, epoch));
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "a caps-only update");
    vigem.pluginReturnVal = false;
    EXPECT(svc.applyController(a.connectionId, "dev1", makeDesc(5, CONTROLLER_TYPE_XBOX), applied,
                               epoch));
    vigem.pluginReturnVal = true;
    EXPECT_EQ((int)applied.result, (int)APPLY_ERR_REPLUG_FAIL);
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "a failed replug on its own");
    auto b = upsert(svc, {makeDesc(0), makeDesc(1), makeDesc(3)}, "devB", "B");
    expectPublishedAckMatchesTheColdState(svc, client, b.token, "another session's first PUT");
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "another session's pads arrive");
    EXPECT_EQ(svc.closeSessionById(b.connectionId, "", CLOSE_REASON_KICKED, false), 3);
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "another session closes");
    auto c = upsert(svc, {makeDesc(0)}, "devC", "C");
    svc.backdateForTest(c.token, 60, 1);
    EXPECT_EQ(svc.reapTimedOut(), 1);
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "another session is reaped");
    a = upsert(svc, {});
    EXPECT(!vigem.busOpen);
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "the bus closes");
    a = upsert(svc, {makeDesc(4, CONTROLLER_TYPE_SWITCHPRO)});
    expectPublishedAckMatchesTheColdState(svc, client, a.token, "the bus reopens");

    TEST("heartbeat: a token the table does not hold gets no ack");
    const int before = client.heartbeatAckCalls;
    svc.handleHeartbeat(b.token);
    EXPECT_EQ(client.heartbeatAckCalls, before);
}

static void test_receivePath_heartbeatNeverWaitsForTheServiceLock() {
    TEST("receive path: a heartbeat is acked without waiting for the service lock");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0), makeDesc(1)});
    EXPECT(finishesWhileServiceLockHeld(svc, client, [&] { svc.handleHeartbeat(r.token); }));
    EXPECT_EQ(client.heartbeatAckCalls, 1);
    EXPECT_EQ(client.lastAckToken, r.token);
    EXPECT_EQ(client.lastAckBitmap, (uint16_t)0b11);
}

static void test_receivePath_streamsNeverWaitForTheServiceLock() {
    TEST("receive path: motion, battery and pad-mode touchpad never wait for the service lock");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_DS4),
                          makeDesc(1, CONTROLLER_TYPE_PLAYSTATION, CAP_MOTION, TOUCHPAD_MODE_OFF),
                          makeDesc(2, CONTROLLER_TYPE_DUALSENSE, 0)});
    const StreamSamples samples(12);
    bool motion = false;
    bool battery = false;
    bool touchpad = false;
    EXPECT(finishesWhileServiceLockHeld(svc, client, [&] {
        motion = svc.handleMotionData(r.token, 0, samples.motion);
        battery = svc.handleBatteryUpdate(r.token, 0, samples.battery);
        touchpad = svc.handleTouchpadData(r.token, 0, samples.touchpad);
        svc.handleTouchpadData(r.token, 1, samples.touchpad);
    }));
    EXPECT(motion);
    EXPECT(battery);
    EXPECT(touchpad);
    EXPECT_EQ(vigem.submitMotionCalls, 1);
    EXPECT_EQ(vigem.submitBatteryCalls, 1);
    EXPECT_EQ(vigem.submitTouchpadCalls, 1);
    PadInfo info{};
    EXPECT(snapshotPad(svc, "dev1", 0, info));
    samples.expectIn(info);
    EXPECT(snapshotPad(svc, "dev1", 1, info));
    EXPECT(info.touchpadActive);

    TEST("receive path: a refused mic frame is logged without waiting for the service lock");
    const auto opus = opusFrame(32);
    bool accepted = true;
    EXPECT(finishesWhileServiceLockHeld(svc, client, [&] {
        accepted = svc.handleMicAudio(r.token, 2, 1, opus.data(), opus.size());
    }));
    EXPECT(!accepted);
    EXPECT_EQ(log.countContaining("never advertised the mic cap"), 1);
}

static void test_micAudio_gatedOnCap() {
    TEST("mic audio: accepted only from slots that advertised CAP_MIC");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC),
                          makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const auto opus = opusFrame(64);
    EXPECT(deliverMic(svc, r.token, 0, 1, opus.data(), opus.size()));

    // CAP_SPEAKER is the other direction and grants nothing here: caps
    // advertise the client's own actuator/source, one bit per direction.
    EXPECT(!deliverMic(svc, r.token, 1, 1, opus.data(), opus.size()));
    EXPECT(log.contains("never advertised the mic cap"));

    // Malformed packets are refused whatever the caps say.
    EXPECT(!deliverMic(svc, r.token, 0, 2, opus.data(), 0));
    EXPECT(!deliverMic(svc, r.token, 0, 2, nullptr, opus.size()));
}

static void test_micAudio_unknownControllerAndToken() {
    TEST("mic audio: unbound slot, out-of-range slot and unknown token all drop");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const auto opus = opusFrame(32);

    EXPECT(!deliverMic(svc, r.token, 3, 0, opus.data(), opus.size()));   // never bound
    EXPECT(!deliverMic(svc, r.token, 200, 0, opus.data(), opus.size())); // past the slot cap
    EXPECT(log.contains("no such bound controller"));

    // An unknown token has no session to log against; a stale or spoofed
    // datagram must not be able to write log lines.
    const int before = log.logCalls;
    EXPECT(!deliverMic(svc, r.token ^ 0xFFFFFFFFu, 0, 0, opus.data(), opus.size()));
    EXPECT_EQ(log.logCalls, before);
}

static void test_micAudio_rateLimitIsPerController() {
    TEST("mic audio: the packets/s ceiling is per controller, not per session");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC),
                          makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const auto opus = opusFrame(48);

    // The window is a whole second, so a tight loop cannot outrun it: exactly
    // MIC_AUDIO_MAX_PACKETS_PER_SEC get through and the overflow is dropped.
    int accepted = 0;
    for (int i = 0; i < MIC_AUDIO_MAX_PACKETS_PER_SEC + 25; ++i) {
        if (deliverMic(svc, r.token, 0, (uint16_t)i, opus.data(), opus.size())) accepted++;
    }
    EXPECT_EQ(accepted, MIC_AUDIO_MAX_PACKETS_PER_SEC);
    EXPECT(log.contains("packets/s"));

    // A flooding slot must not starve its neighbour.
    EXPECT(deliverMic(svc, r.token, 1, 0, opus.data(), opus.size()));
}

static void test_micAudio_replugRestoresAllowance() {
    TEST("mic audio: a replugged pad gets a fresh rate-limit window");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const auto opus = opusFrame(48);
    // Exactly the budget gets through; the packet after it is the first drop.
    int accepted = 0;
    for (int i = 0; i <= MIC_AUDIO_MAX_PACKETS_PER_SEC; ++i) {
        if (deliverMic(svc, r.token, 0, (uint16_t)i, opus.data(), opus.size())) accepted++;
    }
    EXPECT_EQ(accepted, MIC_AUDIO_MAX_PACKETS_PER_SEC);
    EXPECT(!deliverMic(svc, r.token, 0, 999, opus.data(), opus.size()));

    // Identity change forces a replug. Carrying the spent window onto the fresh
    // actuator would swallow the first second of the new stream.
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_MIC)});
    auto back = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    EXPECT(deliverMic(svc, back.token, 0, 0, opus.data(), opus.size()));
}

static void test_micAudio_dropLoggedOncePerSessionPerCause() {
    TEST("mic audio: each drop cause logs once per session, and a re-PUT rearms it");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, 0)});
    const auto opus = opusFrame(32);

    // 50 frames a second of the same mistake must not become 50 log lines.
    for (int i = 0; i < 20; ++i) {
        EXPECT(!deliverMic(svc, r.token, 0, (uint16_t)i, opus.data(), opus.size()));
    }
    EXPECT_EQ(log.countContaining("never advertised the mic cap"), 1);

    // A different cause is worth its own line, once.
    for (int i = 0; i < 20; ++i) {
        EXPECT(!deliverMic(svc, r.token, 4, (uint16_t)i, opus.data(), opus.size()));
    }
    EXPECT_EQ(log.countContaining("no such bound controller"), 1);
    EXPECT_EQ(log.countContaining("never advertised the mic cap"), 1);

    // A re-PUT rotates token/salt/key, so it is a new session: a repeat mistake
    // is diagnosable again instead of silently inheriting the old flag.
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, 0)});
    EXPECT(!deliverMic(svc, r2.token, 0, 0, opus.data(), opus.size()));
    EXPECT_EQ(log.countContaining("never advertised the mic cap"), 2);
}

static void test_micLed_gatedOnCapAndCoalesced() {
    TEST("mic LED: forwarded only to CAP_MIC senders, coalesced, bad states dropped");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    EXPECT_EQ(vigem.setMicLedCallbackCalls, 1);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);

    vigem.fireMicLed(serial0, MIC_LED_STATE_ON);
    EXPECT_EQ(client.micLedCalls, 1);
    EXPECT_EQ((int)client.lastMicLedCtrlIdx, 0);
    EXPECT_EQ((int)client.lastMicLedState, (int)MIC_LED_STATE_ON);

    vigem.fireMicLed(serial0, MIC_LED_STATE_ON); // identical → coalesced
    EXPECT_EQ(client.micLedCalls, 1);

    vigem.fireMicLed(serial0, MIC_LED_STATE_PULSE);
    EXPECT_EQ(client.micLedCalls, 2);
    EXPECT_EQ((int)client.lastMicLedState, (int)MIC_LED_STATE_PULSE);
    vigem.fireMicLed(serial0, MIC_LED_STATE_OFF);
    EXPECT_EQ(client.micLedCalls, 3);

    // CAP_SPEAKER does not open this path: the lamp reports a microphone's
    // state, so it rides CAP_MIC or not at all.
    vigem.fireMicLed(serial1, MIC_LED_STATE_ON);
    EXPECT_EQ(client.micLedCalls, 3);

    vigem.fireMicLed(9999, MIC_LED_STATE_ON); // stray serial → dropped
    EXPECT_EQ(client.micLedCalls, 3);

    // Out-of-vocabulary state bytes are a decode bug or a hostile report;
    // dropped rather than forwarded for the client to guess at.
    vigem.fireMicLed(serial0, MIC_LED_STATE_COUNT);
    vigem.fireMicLed(serial0, 0xFF);
    EXPECT_EQ(client.micLedCalls, 3);
}

// Interleaved stereo the speaker path can encode. Non-silent so a wrong frame
// count is visible as a wrong packet count rather than as identical silence,
// and so the exact-silence suppression in sendSpeakerFrameLocked does not eat
// frames a test meant to send.
static std::vector<int16_t> speakerPcm(size_t frames, int frameIndex = 0) {
    std::vector<int16_t> pcm(frames * AUDIO_SPEAKER_CHANNELS);
    for (size_t i = 0; i < frames; i++) {
        const double t =
            (frameIndex * (double)AUDIO_FRAME_SAMPLES + (double)i) / AUDIO_SAMPLE_RATE_HZ;
        pcm[i * 2 + 0] = (int16_t)(9000.0 * std::sin(2.0 * 3.14159265358979 * 330.0 * t));
        pcm[i * 2 + 1] = (int16_t)(4000.0 * std::sin(2.0 * 3.14159265358979 * 550.0 * t));
    }
    return pcm;
}

static void test_speakerAudio_gatedOnCap() {
    TEST("speaker audio: backend frames gated on CAP_SPEAKER, strays and empties dropped");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    EXPECT_EQ(vigem.setSpeakerAudioCallbackCalls, 1);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);

    const auto pcm = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));

    // CAP_MIC is the other direction: encoding for a client that would drop the
    // frame is pure wasted CPU, so the gate is before the encoder.
    EXPECT(!svc.handleSpeakerAudioFromBackend(serial1, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleSpeakerAudioFromBackend(9999, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleSpeakerAudioFromBackend(serial0, nullptr, AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), 0));

    // The registered backend callback lands on the same path.
    vigem.fireSpeakerAudio(serial0, pcm.data(), AUDIO_FRAME_SAMPLES);

    // Two whole windows got through the gate (the direct call and the callback)
    // and each became exactly one wire packet; everything the gate refused
    // produced nothing, which is what makes this an encoder-side gate rather
    // than a send-side one.
    EXPECT_EQ(client.speakerAudioCalls, 2);
    EXPECT_EQ((int)client.lastSpeakerAudioCtrlIdx, 0);
    EXPECT(!client.lastSpeakerAudioOpus.empty());
}

// ---- controller audio: exact-silence suppression ----------------------------

// Windows renders digital zeros into the pad's endpoint whenever nothing is
// playing to it. Encoding those cost ~28 kbps of Opus and ~52 kbps on the wire
// once framing is counted, for a stream carrying nothing.
static void test_speakerAudio_exactSilenceIsNotSent() {
    TEST("speaker audio: an all-zero window produces no packet at all");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const std::vector<int16_t> silence(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS, 0);
    for (int i = 0; i < 50; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.speakerAudioCalls, 0);

    TEST("speaker audio: suppression does not burn sequence numbers");
    // A suppressed window is not a hole, so it must not advance seq: a client
    // that saw a jump would run PLC over a gap with no signal to guess at, and
    // Opus would invent noise where the game wrote none.
    const auto tone = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);

    TEST("speaker audio: seq stays contiguous across a silent stretch");
    for (int i = 0; i < 25; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 2);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 1);
}

static void test_speakerAudio_anythingAudibleStillGoes() {
    TEST("speaker audio: one non-zero sample in a window is enough to send it");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const size_t samples = (size_t)AUDIO_FRAME_SAMPLES * AUDIO_SPEAKER_CHANNELS;
    for (size_t at : {(size_t)0, samples / 2, samples - 1}) {
        std::vector<int16_t> nearly(samples, 0);
        nearly[at] = 1; // the quietest representable sample
        const int before = client.speakerAudioCalls;
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, nearly.data(), AUDIO_FRAME_SAMPLES));
        EXPECT_EQ(client.speakerAudioCalls, before + 1);
    }

    TEST("speaker audio: a half-silent window is still audible content");
    std::vector<int16_t> half(samples, 0);
    const auto tone = speakerPcm(AUDIO_FRAME_SAMPLES, 1);
    for (size_t i = samples / 2; i < samples; i++) half[i] = tone[i];
    const int before = client.speakerAudioCalls;
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, half.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, before + 1);
}

// ---- controller audio: the host's per-direction switches --------------------

static void test_audioPolicy_defaultsToBothOn() {
    TEST("audio policy: a service with no policy wired streams both directions");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC | CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const auto tone = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 1);

    const auto opus = opusFrame(32);
    EXPECT(deliverMic(svc, r.token, 0, 0, opus.data(), opus.size()));
}

static void test_audioPolicy_speakerOffStopsTheStream() {
    TEST("audio policy: speaker off sends nothing, even for audible content");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    svc.setAudioPolicy(ControllerAudioPolicy{true, false});

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const auto tone = speakerPcm(AUDIO_FRAME_SAMPLES, 0);

    for (int i = 0; i < 10; i++) {
        EXPECT(!svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.speakerAudioCalls, 0);

    TEST("audio policy: the speaker gate is read per frame, not cached at plug");
    // The whole point of gating the wire rather than the persona: the pad keeps
    // its Windows endpoints, so the switch has to reach a stream already
    // playing instead of waiting for a replug.
    svc.setAudioPolicy(ControllerAudioPolicy{true, true});
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);

    svc.setAudioPolicy(ControllerAudioPolicy{true, false});
    EXPECT(!svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 1);

    TEST("audio policy: a gated speaker frame burns no sequence number");
    svc.setAudioPolicy(ControllerAudioPolicy{true, true});
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 1);
}

static void test_audioPolicy_micOffDropsWithAReason() {
    TEST("audio policy: mic off drops the frame before it reaches the backend");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    svc.setAudioPolicy(ControllerAudioPolicy{false, true});

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const auto opus = opusFrame(32);
    for (int i = 0; i < 20; i++) {
        EXPECT(!deliverMic(svc, r.token, 0, (uint16_t)i, opus.data(), opus.size()));
    }
    EXPECT_EQ(vigem.submitMicAudioCalls, 0);

    TEST("audio policy: the host-off drop logs once per session, with its own cause");
    // The client cannot see this setting, so a mic going nowhere has to leave
    // something behind to diagnose it with -- but only one line, not 50 a second.
    EXPECT_EQ(log.countContaining("controller microphone is off on the host"), 1);

    TEST("audio policy: a capless sender is still told about its own mistake first");
    auto r2 = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, 0)}, "devB", "B");
    EXPECT(!deliverMic(svc, r2.token, 0, 0, opus.data(), opus.size()));
    EXPECT_EQ(log.countContaining("never advertised the mic cap"), 1);

    TEST("audio policy: the mic gate is read per frame too");
    svc.setAudioPolicy(ControllerAudioPolicy{true, true});
    EXPECT(deliverMic(svc, r.token, 0, 100, opus.data(), opus.size()));

    TEST("audio policy: a host-disabled mic frame consumes no rate-limit budget");
    // Checked before the window so a direction that is off cannot be used to
    // exhaust the budget a re-enabled one would need.
    svc.setAudioPolicy(ControllerAudioPolicy{false, true});
    for (int i = 0; i < MIC_AUDIO_MAX_PACKETS_PER_SEC * 2; i++) {
        EXPECT(!deliverMic(svc, r.token, 0, (uint16_t)(200 + i), opus.data(), opus.size()));
    }
    svc.setAudioPolicy(ControllerAudioPolicy{true, true});
    EXPECT(deliverMic(svc, r.token, 0, 900, opus.data(), opus.size()));
    EXPECT_EQ(log.countContaining("packets/s"), 0);
}

static void test_audioPolicy_directionsAreIndependent() {
    TEST("audio policy: turning one direction off leaves the other alone");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    svc.setAudioPolicy(ControllerAudioPolicy{true, false});

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC | CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const auto tone = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(!svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 0);

    // Acceptance, not backend submission: opusFrame is a synthetic gate
    // fixture the real decoder rejects, and the decode path has its own tests.
    // What matters here is that the mic direction was never gated.
    const auto opus = opusFrame(32);
    for (uint16_t seq = 0; seq < 4; seq++) {
        EXPECT(deliverMic(svc, r.token, 0, seq, opus.data(), opus.size()));
    }
    EXPECT_EQ(log.countContaining("controller microphone is off on the host"), 0);

    TEST("audio policy: mic LED still rides CAP_MIC, not the host's mic switch");
    // The lamp reports what the game asked for. Muting the host's intake does
    // not make the game's request untrue, and the client renders it against its
    // own mute state anyway.
    vigem.fireMicLed(serial0, MIC_LED_STATE_ON);
    EXPECT_EQ(client.micLedCalls, 1);
}

// ---- controller audio: the codec paths --------------------------------------

// Real 20 ms mic packets from the production encoder, so the service decodes
// what a client would actually send rather than a hand-rolled byte string.
struct MicPacketSource {
    std::unique_ptr<IAudioEncoder> enc =
        satellite::audio::OpusStreamEncoder::create(satellite::audio::Stream::Mic);
    int frameIndex = 0;

    std::vector<uint8_t> next() {
        std::vector<int16_t> src(AUDIO_FRAME_SAMPLES);
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            const double t = (frameIndex * (double)AUDIO_FRAME_SAMPLES + i) / AUDIO_SAMPLE_RATE_HZ;
            src[i] = (int16_t)(7000.0 * std::sin(2.0 * 3.14159265358979 * 220.0 * t) +
                               3000.0 * std::sin(2.0 * 3.14159265358979 * 660.0 * t));
        }
        frameIndex++;
        uint8_t buf[1024];
        const size_t n = enc->encode(src.data(), AUDIO_FRAME_SAMPLES, buf, sizeof(buf));
        return {buf, buf + n};
    }
};

static void test_micAudio_aPadThatReadsAsGoneIsNotAMissingMicrophone() {
    TEST("mic audio: a pad its backend no longer counts as plugged (one it refused) drops the "
         "audio without logging that the pad has no microphone endpoint");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    {
        std::lock_guard<std::mutex> lk(vigem.pluggedMtx);
        vigem.pluggedSet.erase(serial0);
    }
    vigem.submitMicAudioReturnVal = false;
    MicPacketSource mic;
    for (uint16_t seq = 0; seq < 3; seq++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, seq, pkt.data(), pkt.size()));
    }
    EXPECT(vigem.submitMicAudioCalls >= 1);
    EXPECT_EQ(log.countContaining("no microphone endpoint"), 0);
}

static void test_micAudio_aDisabledPadIsNotAMissingMicrophone() {
    TEST("mic audio: a pad whose audio function its host disabled drops the audio without logging "
         "that the pad has no microphone endpoint");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    vigem.audioDisabledSet.insert(serialOfSlot(svc, 0));
    vigem.submitMicAudioReturnVal = false;
    MicPacketSource mic;
    for (uint16_t seq = 0; seq < 3; seq++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, seq, pkt.data(), pkt.size()));
    }
    EXPECT(vigem.submitMicAudioCalls >= 1);
    EXPECT_EQ(log.countContaining("no microphone endpoint"), 0);
}

static void test_micAudio_decodesRealPacketsToTheBackend() {
    TEST("mic audio: real Opus frames decode to 20 ms of PCM on the pad's mic endpoint");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    MicPacketSource mic;

    for (int i = 0; i < 10; i++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkt.data(), pkt.size()));
        EXPECT_EQ(vigem.submitMicAudioCalls, i + 1);
    }
    // One wire frame is one 20 ms window, mono, routed to the pad this slot
    // actually plugged.
    EXPECT_EQ(vigem.lastMicAudioSamples, (size_t)AUDIO_FRAME_SAMPLES);
    EXPECT_EQ(vigem.lastMicAudioSerial, serial0);
    // Real audio came out, not a zeroed buffer: a service that counted frames
    // without decoding them would pass every assertion above.
    EXPECT(vigem.lastMicAudioEnergy() > 10000.0);

    // A backend with no mic endpoint on this serial says so, and that is not an
    // error: senders keep streaming and the service keeps accepting. The
    // client cannot see where its audio went, so the log gets one line per
    // session for it, not one per frame.
    vigem.submitMicAudioReturnVal = false;
    const auto pkt = mic.next();
    EXPECT(deliverMic(svc, r.token, 0, 10, pkt.data(), pkt.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 11);
    EXPECT_EQ(log.countContaining("no microphone endpoint"), 1);
    const auto pkt2 = mic.next();
    EXPECT(deliverMic(svc, r.token, 0, 11, pkt2.data(), pkt2.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 12);
    EXPECT_EQ(log.countContaining("no microphone endpoint"), 1);
    vigem.submitMicAudioReturnVal = true;

    // A packet claiming twice the wire's window (Opus TOC frame-count code 1
    // over a duplicated body) decodes to nothing rather than overrunning the
    // fixed 20 ms buffer the decode path hands the codec. Accepted at the gate,
    // dropped at the decoder, no PCM.
    const auto base = mic.next();
    std::vector<uint8_t> twoFrames;
    twoFrames.push_back((uint8_t)((base[0] & 0xFCU) | 0x01U));
    twoFrames.insert(twoFrames.end(), base.begin() + 1, base.end());
    twoFrames.insert(twoFrames.end(), base.begin() + 1, base.end());
    const int before = vigem.submitMicAudioCalls;
    EXPECT(deliverMic(svc, r.token, 0, 12, twoFrames.data(), twoFrames.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, before);
}

static void test_micAudio_withoutCodecAcceptsAndDrops() {
    TEST("mic audio: with no codec wired the gates still run and the frame is dropped");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log); // no factory

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    for (int i = 0; i < 4; i++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkt.data(), pkt.size()));
    }
    // Accepted (it passed every gate) but nowhere to go. This is the pre-SAT-2
    // behaviour, kept deliberately so a build without a codec degrades to
    // "no audio" rather than to a broken session.
    EXPECT_EQ(vigem.submitMicAudioCalls, 0);
}

static void test_micAudio_gapConcealedAndReorderHealed() {
    TEST("mic audio: a skipped seq is concealed; a swapped pair is reordered, not concealed");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    std::vector<std::vector<uint8_t>> pkts;
    pkts.reserve(12);
    for (int i = 0; i < 12; i++) pkts.push_back(mic.next());

    for (int i = 0; i < 4; i++) {
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkts[i].data(), pkts[i].size()));
    }
    EXPECT_EQ(vigem.submitMicAudioCalls, 4);

    // Frame 4 is lost. Packet 5 alone proves nothing (it could be a reorder),
    // so nothing is submitted yet: the 40 ms window is exactly the price of not
    // concealing a frame that was merely out of order.
    EXPECT(deliverMic(svc, r.token, 0, 5, pkts[5].data(), pkts[5].size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 4);

    // Packet 6 lands 2 ahead of the missing one, which settles it: the gap is
    // filled (from packet 5's in-band FEC copy of frame 4), then 5 and 6 play.
    EXPECT(deliverMic(svc, r.token, 0, 6, pkts[6].data(), pkts[6].size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 7);
    EXPECT_EQ(vigem.lastMicAudioSamples, (size_t)AUDIO_FRAME_SAMPLES);
    // The concealed frame is audio in its own right, not a hole padded with
    // zeros: submission 4 is the one the decoder invented for the lost packet.
    EXPECT_EQ((int)vigem.micAudioEnergies.size(), 7);
    EXPECT(vigem.micAudioEnergies[4] > 10000.0);
    EXPECT(vigem.micAudioEnergies[5] > 10000.0);
    EXPECT(vigem.lastMicAudioEnergy() > 10000.0);

    // A one-frame swap costs nothing: 8 before 7 waits, then both go together.
    EXPECT(deliverMic(svc, r.token, 0, 8, pkts[8].data(), pkts[8].size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 7);
    EXPECT(deliverMic(svc, r.token, 0, 7, pkts[7].data(), pkts[7].size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 9);

    // And the frame that finally turns up after its slot was concealed is
    // refused rather than played out of order.
    EXPECT(!deliverMic(svc, r.token, 0, 4, pkts[4].data(), pkts[4].size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 9);
}

static void test_micAudio_streamsPastTheRateWindow() {
    TEST("mic audio: a stream longer than one rate window keeps decoding");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    // Four seconds of speech at the wire's 50 packets/s. The limiter counts
    // wall-clock seconds and a test loop outruns them, so the window is
    // reopened on the cadence a real second would (see resetMicRateWindowForTest).
    const int frames = 200;
    for (int i = 0; i < frames; i++) {
        if (i % MIC_AUDIO_MAX_PACKETS_PER_SEC == 0) svc.resetMicRateWindowForTest(r.token, 0);
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkt.data(), pkt.size()));
    }
    EXPECT_EQ(vigem.submitMicAudioCalls, frames);
    EXPECT(vigem.lastMicAudioEnergy() > 10000.0);
}

static void test_micAudio_seqWrapsMidStream() {
    TEST("mic audio: the u16 seq wrapping past 0xFFFF is not a 65k-frame gap");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    // Straddle the wrap: a client that has been talking for 22 minutes hits it,
    // and reading 0x0000 as ancient would silence the stream from there on.
    for (int i = 0; i < 6; i++) {
        svc.resetMicRateWindowForTest(r.token, 0);
        const auto seq = (uint16_t)(0xFFFD + i);
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, seq, pkt.data(), pkt.size()));
        EXPECT_EQ(vigem.submitMicAudioCalls, i + 1);
    }
}

static void test_micAudio_codecStateIsPerControllerAndDiesWithThePad() {
    TEST("mic audio: each pad decodes its own stream, and a replug starts a fresh one");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC),
                          makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);
    MicPacketSource mic;

    // Slot 0 gets to seq 40; slot 1 then starts its own stream at 0. A shared
    // window would read that as 40 frames in the past and drop it.
    for (int i = 0; i < 41; i++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkt.data(), pkt.size()));
    }
    EXPECT_EQ(vigem.submitMicAudioCalls, 41);
    EXPECT_EQ(vigem.lastMicAudioSerial, serial0);

    const auto slot1 = mic.next();
    EXPECT(deliverMic(svc, r.token, 1, 0, slot1.data(), slot1.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 42);
    EXPECT_EQ(vigem.lastMicAudioSerial, serial1);

    // Identity change forces a replug. The new pad is a new stream: its decoder
    // must not carry the old pad's filter state, and its window must not treat
    // a restarted seq as 40 frames of history.
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_MIC),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    // A re-PUT rotates the token, so the stream continues under the new one.
    auto again = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC),
                              makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    const int before = vigem.submitMicAudioCalls;
    const uint32_t serial0b = serialOfSlot(svc, 0);
    EXPECT(serial0b != serial0);

    MicPacketSource fresh;
    const auto restart = fresh.next();
    EXPECT(deliverMic(svc, again.token, 0, 0, restart.data(), restart.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, before + 1);
    EXPECT_EQ(vigem.lastMicAudioSerial, serial0b);
    EXPECT(vigem.lastMicAudioEnergy() > 10000.0);
}

static void test_micAudio_unboundSlotSubmitsNothing() {
    TEST("mic audio: an unbound slot decodes nothing, and rebinding starts clean");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    for (int i = 0; i < 5; i++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkt.data(), pkt.size()));
    }
    EXPECT_EQ(vigem.submitMicAudioCalls, 5);

    // Unbind the slot. Frames that were already in flight must find nothing to
    // decode into: the codec state went with the pad.
    auto gone = upsert(svc, {});
    const auto strayPkt = mic.next();
    EXPECT(!deliverMic(svc, gone.token, 0, 5, strayPkt.data(), strayPkt.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 5);

    // Rebinding gives a fresh stream, seq and all.
    auto back = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource fresh;
    const auto pkt = fresh.next();
    EXPECT(deliverMic(svc, back.token, 0, 0, pkt.data(), pkt.size()));
    EXPECT_EQ(vigem.submitMicAudioCalls, 6);
}

struct CountingMicCodecs : IAudioCodecFactory {
    satellite::audio::OpusCodecFactory real;
    std::atomic<int> liveDecoders{0};
    std::atomic<int> createdDecoders{0};
    std::atomic<int> destroyedDecoders{0};

    struct Counted : IAudioDecoder {
        std::unique_ptr<IAudioDecoder> inner;
        std::atomic<int>& live;
        std::atomic<int>& destroyed;
        Counted(std::unique_ptr<IAudioDecoder> decoder, std::atomic<int>& counter,
                std::atomic<int>& destroyedCounter)
            : inner(std::move(decoder)), live(counter), destroyed(destroyedCounter) {
            live.fetch_add(1);
        }
        ~Counted() override {
            live.fetch_sub(1);
            destroyed.fetch_add(1);
        }
        size_t decode(const uint8_t* opus, size_t opusLen, int16_t* pcm,
                      size_t maxFrames) override {
            return inner->decode(opus, opusLen, pcm, maxFrames);
        }
        size_t conceal(int16_t* pcm, size_t maxFrames) override {
            return inner->conceal(pcm, maxFrames);
        }
        size_t decodeFec(const uint8_t* opus, size_t opusLen, int16_t* pcm,
                         size_t maxFrames) override {
            return inner->decodeFec(opus, opusLen, pcm, maxFrames);
        }
    };

    std::unique_ptr<IAudioDecoder> makeMicDecoder() override {
        auto decoder = real.makeMicDecoder();
        if (!decoder) return nullptr;
        createdDecoders.fetch_add(1);
        return std::make_unique<Counted>(std::move(decoder), liveDecoders, destroyedDecoders);
    }
    std::unique_ptr<IAudioEncoder> makeSpeakerEncoder() override {
        return real.makeSpeakerEncoder();
    }
    std::unique_ptr<IAudioEncoder> makeHapticEncoder() override { return real.makeHapticEncoder(); }
};

static void test_micAudio_decodesOnTheMicWorker() {
    TEST("mic audio: packets decode and reach the pad on the mic worker, not the receive thread");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    for (int i = 0; i < 8; i++) {
        const auto pkt = mic.next();
        EXPECT(svc.handleMicAudio(r.token, 0, static_cast<uint16_t>(i), pkt.data(), pkt.size()));
    }
    EXPECT(svc.drainMicForTest());
    EXPECT_EQ(vigem.submitMicAudioCalls, 8);
    const std::thread::id worker = svc.micThreadForTest();
    EXPECT(worker != std::thread::id{});
    EXPECT(worker != std::this_thread::get_id());
    int foreign = 0;
    for (const std::thread::id caller : vigem.micCallers) {
        if (caller != worker) foreign++;
    }
    EXPECT_EQ(foreign, 0);
}

static void test_micAudio_decoderFollowsThePlugGeneration() {
    TEST("mic audio: a pad's decoder lives as long as the plug it was made for");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    CountingMicCodecs codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    for (int i = 0; i < 3; i++) {
        const auto pkt = mic.next();
        EXPECT(deliverMic(svc, r.token, 0, static_cast<uint16_t>(i), pkt.data(), pkt.size()));
    }
    EXPECT_EQ(codecs.liveDecoders.load(), 1);

    TEST("mic audio: a replug frees the old pad's decoder and pre-stages the new pad's own");
    const int createdBeforeReplug = codecs.createdDecoders.load();
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_MIC)});
    auto back = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    svc.drainMicForTest();
    EXPECT(codecs.destroyedDecoders.load() >= 1);
    EXPECT_EQ(codecs.liveDecoders.load(), 1);
    const int createdAfterReplug = codecs.createdDecoders.load();
    EXPECT(createdAfterReplug > createdBeforeReplug);
    MicPacketSource fresh;
    const auto pkt = fresh.next();
    EXPECT(deliverMic(svc, back.token, 0, 0, pkt.data(), pkt.size()));
    EXPECT_EQ(codecs.createdDecoders.load(), createdAfterReplug); // zero lazy alloc on Mic thread
    EXPECT_EQ(codecs.liveDecoders.load(), 1);

    TEST("mic audio: removing the pad frees its decoder");
    upsert(svc, {});
    svc.drainMicForTest();
    EXPECT_EQ(codecs.liveDecoders.load(), 0);
}

static void test_receivePath_micFramesNeverWaitForTheServiceLock() {
    TEST("receive path: an accepted mic frame is handed on without waiting for the service lock");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    const auto pkt = mic.next();
    bool handed = false;
    EXPECT(finishesWhileServiceLockHeld(
        svc, client, [&] { handed = svc.handleMicAudio(r.token, 0, 0, pkt.data(), pkt.size()); }));
    EXPECT(handed);
    EXPECT(svc.drainMicForTest());
    EXPECT_EQ(vigem.submitMicAudioCalls, 1);
    EXPECT(vigem.lastMicAudioEnergy() > 10000.0);
}

static void test_audioCounts_trackTheMicStream() {
    TEST("audio counts: accepted, decoded, FEC-recovered and late all agree with the backend");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC)});
    MicPacketSource mic;
    std::vector<std::vector<uint8_t>> pkts;
    pkts.reserve(12);
    for (int i = 0; i < 12; i++) pkts.push_back(mic.next());

    for (int i = 0; i < 4; i++) {
        EXPECT(deliverMic(svc, r.token, 0, (uint16_t)i, pkts[i].data(), pkts[i].size()));
    }
    auto c = svc.audioCounts();
    EXPECT_EQ(c.micAccepted, (uint64_t)4);
    EXPECT_EQ(c.micDecoded, (uint64_t)4);
    EXPECT_EQ(c.micFecRecovered, (uint64_t)0);
    EXPECT_EQ(c.micConcealed, (uint64_t)0);
    EXPECT_EQ(c.micLate, (uint64_t)0);

    EXPECT(deliverMic(svc, r.token, 0, 5, pkts[5].data(), pkts[5].size()));
    c = svc.audioCounts();
    EXPECT_EQ(c.micAccepted, (uint64_t)5);
    EXPECT_EQ(c.micDecoded, (uint64_t)4);

    EXPECT(deliverMic(svc, r.token, 0, 6, pkts[6].data(), pkts[6].size()));
    c = svc.audioCounts();
    EXPECT_EQ(c.micAccepted, (uint64_t)6);
    EXPECT_EQ(c.micFecRecovered, (uint64_t)1);
    EXPECT_EQ(c.micDecoded, (uint64_t)6);
    EXPECT_EQ(c.micConcealed, (uint64_t)0);
    EXPECT_EQ(c.micDecoded + c.micFecRecovered + c.micConcealed,
              (uint64_t)vigem.submitMicAudioCalls);

    EXPECT(!deliverMic(svc, r.token, 0, 4, pkts[4].data(), pkts[4].size()));
    c = svc.audioCounts();
    EXPECT_EQ(c.micLate, (uint64_t)1);
    EXPECT_EQ(c.micAccepted, (uint64_t)6);

    TEST("audio counts: a gate rejection is a drop, never an accept");
    EXPECT(!deliverMic(svc, r.token, 1, 0, pkts[0].data(), pkts[0].size()));
    c = svc.audioCounts();
    EXPECT_EQ(c.micDropped, (uint64_t)1);
    EXPECT_EQ(c.micAccepted, (uint64_t)6);
}

static void test_audioCounts_separateSuppressedSilenceFromSentFrames() {
    TEST("audio counts: suppressed silence is counted, not sent");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const std::vector<int16_t> silence(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS, 0);
    for (int i = 0; i < 50; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    }
    auto c = svc.audioCounts();
    EXPECT_EQ(c.speakerSilenceSuppressed, (uint64_t)50);
    EXPECT_EQ(c.speakerSent, (uint64_t)0);
    EXPECT_EQ((uint64_t)client.speakerAudioCalls, c.speakerSent);

    const auto tone = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tone.data(), AUDIO_FRAME_SAMPLES));
    c = svc.audioCounts();
    EXPECT_EQ(c.speakerSent, (uint64_t)1);
    EXPECT_EQ(c.speakerSilenceSuppressed, (uint64_t)50);
    EXPECT_EQ(c.speakerEncodeFailed, (uint64_t)0);
    EXPECT_EQ((uint64_t)client.speakerAudioCalls, c.speakerSent);
}

static void test_speakerAudio_oneWindowBecomesOneWirePacket() {
    TEST("speaker audio: a 20 ms window becomes one decodable Opus packet on the wire");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const auto pcm = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT_EQ((int)client.lastSpeakerAudioCtrlIdx, 0);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);
    EXPECT(!client.lastSpeakerAudioOpus.empty());
    // Fits a datagram with room to spare, which is why the 1500-byte ceiling
    // absorbs a VBR spike instead of being approached.
    EXPECT(client.lastSpeakerAudioOpus.size() <
           (size_t)(MAX_INNER_PAYLOAD_BYTES - AUDIO_WIRE_HEADER_BYTES));

    // What went out is a real stereo 20 ms packet, not a length-shaped blob:
    // decoding it with the client's half of the codec gives the window back.
    auto dec = satellite::audio::OpusStreamDecoder::create(satellite::audio::Stream::Speaker);
    EXPECT(dec != nullptr);
    if (!dec) return;
    std::vector<int16_t> out(static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS, 0);
    EXPECT_EQ(dec->decode(client.lastSpeakerAudioOpus.data(), client.lastSpeakerAudioOpus.size(),
                          out.data(), AUDIO_FRAME_SAMPLES),
              (size_t)AUDIO_FRAME_SAMPLES);
}

static void test_speakerAudio_partialBatchesBuffer() {
    TEST("speaker audio: partial and multi-window batches are re-framed to exact 20 ms packets");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    // A backend hands over whatever its ring held, which is a batch boundary,
    // not a codec boundary. Half a window is not a packet.
    const size_t half = AUDIO_FRAME_SAMPLES / 2;
    const auto firstHalf = speakerPcm(half, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, firstHalf.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 0);

    // The second half completes it: exactly one packet, not two short ones.
    const auto secondHalf = speakerPcm(half, 1);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, secondHalf.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);

    // Two and a half windows: two packets out, half a window carried forward.
    const size_t batch = static_cast<size_t>(AUDIO_FRAME_SAMPLES) * 2 + half;
    const auto big = speakerPcm(batch, 2);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, big.data(), batch));
    EXPECT_EQ(client.speakerAudioCalls, 3);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 2);

    // ...and the carried half joins the next batch rather than being dropped.
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, secondHalf.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 4);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 3);

    // A one-frame dribble is buffered, never emitted as a runt packet.
    const auto dribble = speakerPcm(1, 5);
    for (int i = 0; i < 16; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, dribble.data(), 1));
    }
    EXPECT_EQ(client.speakerAudioCalls, 4);
}

static void test_speakerAudio_seqIsPerControllerAndWraps() {
    TEST("speaker audio: seq counts per controller and wraps through 0xFFFF");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER),
                          makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);
    const auto pcm = speakerPcm(AUDIO_FRAME_SAMPLES, 0);

    for (int i = 0; i < 3; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
        EXPECT_EQ((int)client.lastSpeakerAudioSeq, i);
    }
    // Slot 1 numbers its own stream: the client demuxes by ctrlIdx, so a shared
    // counter would make one pad's gaps look like the other's.
    EXPECT(svc.handleSpeakerAudioFromBackend(serial1, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ((int)client.lastSpeakerAudioCtrlIdx, 1);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ((int)client.lastSpeakerAudioCtrlIdx, 0);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 3);

    // The wrap is 22 minutes of audio away, so it is reached through the test
    // seam rather than by encoding 65536 frames to get there.
    svc.setSpeakerSeqForTest(r.token, 0, 0xFFFE);
    const uint16_t expected[] = {0xFFFE, 0xFFFF, 0x0000, 0x0001};
    for (uint16_t want : expected) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
        EXPECT_EQ((int)client.lastSpeakerAudioSeq, (int)want);
    }
}

static void test_speakerAudio_encoderStateDiesWithThePad() {
    TEST("speaker audio: a replug resets the encoder, the seq and the buffered remainder");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const auto whole = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    for (int i = 0; i < 3; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, whole.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.speakerAudioCalls, 3);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 2);

    // Leave half a window buffered, then replug.
    const size_t half = AUDIO_FRAME_SAMPLES / 2;
    const auto tail = speakerPcm(half, 3);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, tail.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 3);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_SPEAKER)});
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0b = serialOfSlot(svc, 0);
    EXPECT(serial0b != serial0);

    // Half a window from the NEW pad must not be completed by half a window
    // from the old one: that would splice two different streams into one packet.
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0b, tail.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 3);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0b, tail.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 4);
    // Fresh pad, fresh numbering: seq back to 0 is the observable proof that
    // the whole audio state (encoder included) went with the old pad.
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);
}

static void test_speakerAudio_withoutCodecSendsNothing() {
    TEST("speaker audio: with no codec wired the gate still runs and nothing is sent");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log); // no factory

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const auto pcm = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 0);
}

// ---- controller audio: the haptics lane ------------------------------------
//
// Channels 3/4 of the DualSense OUT endpoint. A sender that can play the
// waveform (CAP_HAPTIC_AUDIO) gets it as MSG_HAPTIC_AUDIO on its own seq; a
// sender with plain motors (CAP_RUMBLE only) gets each window reduced to
// motor strength on the MSG_RUMBLE path; both at once never happens.

static std::vector<int16_t> hapticPcm(size_t frames, double leftPeak, double rightPeak,
                                      int frameIndex = 0) {
    std::vector<int16_t> pcm(frames * AUDIO_HAPTIC_CHANNELS);
    for (size_t i = 0; i < frames; i++) {
        const double t =
            (frameIndex * (double)AUDIO_FRAME_SAMPLES + (double)i) / AUDIO_SAMPLE_RATE_HZ;
        pcm[i * 2 + 0] = (int16_t)(leftPeak * std::sin(2.0 * 3.14159265358979 * 120.0 * t));
        pcm[i * 2 + 1] = (int16_t)(rightPeak * std::sin(2.0 * 3.14159265358979 * 240.0 * t));
    }
    return pcm;
}

static void test_hapticAudio_waveformToCapableSender() {
    TEST("haptic audio: a CAP_HAPTIC_AUDIO sender gets the waveform, never a rumble");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    EXPECT_EQ(vigem.setHapticAudioCallbackCalls, 1);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_HAPTIC_AUDIO | CAP_RUMBLE),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);

    const auto pcm = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 1);
    EXPECT_EQ((int)client.lastHapticAudioCtrlIdx, 0);
    EXPECT_EQ((int)client.lastHapticAudioSeq, 0);
    EXPECT(!client.lastHapticAudioOpus.empty());
    // The waveform is the rendering; nothing else moves.
    EXPECT_EQ(client.rumbleCalls, 0);
    EXPECT_EQ(client.speakerAudioCalls, 0);

    // The registered backend callback lands on the same path.
    vigem.fireHapticAudio(serial0, pcm.data(), AUDIO_FRAME_SAMPLES);
    EXPECT_EQ(client.hapticAudioCalls, 2);
    EXPECT_EQ((int)client.lastHapticAudioSeq, 1);

    TEST("haptic audio: CAP_SPEAKER is a different lane and does not admit haptics");
    EXPECT(!svc.handleHapticAudioFromBackend(serial1, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 2);
    EXPECT_EQ(client.rumbleCalls, 0);

    TEST("haptic audio: strays and empties dropped");
    EXPECT(!svc.handleHapticAudioFromBackend(9999, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleHapticAudioFromBackend(serial0, nullptr, AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleHapticAudioFromBackend(serial0, pcm.data(), 0));
    EXPECT_EQ(client.hapticAudioCalls, 2);

    TEST("haptic audio: exact silence is suppressed and burns no seq");
    const std::vector<int16_t> silence(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_HAPTIC_CHANNELS, 0);
    for (int i = 0; i < 20; i++) {
        EXPECT(svc.handleHapticAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.hapticAudioCalls, 2);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 3);
    EXPECT_EQ((int)client.lastHapticAudioSeq, 2);

    TEST("haptic audio: the two outbound lanes number independently");
    // Same type, wider caps: the slot converges in place (no replug), so the
    // haptic lane keeps counting from where it was while the speaker lane
    // starts from zero.
    const auto spk = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE,
                          bits::low16(bits::u32(CAP_HAPTIC_AUDIO) | CAP_SPEAKER | CAP_RUMBLE))});
    const uint32_t serial0b = serialOfSlot(svc, 0);
    EXPECT_EQ(serial0b, serial0);
    for (int i = 0; i < 3; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0b, spk.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT(svc.handleHapticAudioFromBackend(serial0b, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 2);
    EXPECT_EQ((int)client.lastHapticAudioSeq, 3);
}

static void test_hapticAudio_reducedToRumbleForMotorSenders() {
    TEST("haptic audio: a CAP_RUMBLE-only sender gets each window as motor strength");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE),
                 makeDesc(1, CONTROLLER_TYPE_DUALSENSE, CAP_LIGHTBAR)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);

    // Left lane loud, right lane quiet: left is the strong motor.
    const auto loudLeft = hapticPcm(AUDIO_FRAME_SAMPLES, 32767.0, 8000.0);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, loudLeft.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 0);
    EXPECT_EQ(client.rumbleCalls, 1);
    EXPECT_EQ((int)client.lastRumbleCtrlIdx, 0);
    EXPECT(client.lastRumble.strongMagnitude > 60000);
    EXPECT(client.lastRumble.weakMagnitude > 10000 && client.lastRumble.weakMagnitude < 20000);
    // Haptic-only levels carry the short duration, so a stream that stops
    // takes the motor with it.
    EXPECT_EQ(client.lastRumble.durationMs, satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS);

    TEST("haptic audio: silence reduces to a stop, once");
    const std::vector<int16_t> silence(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_HAPTIC_CHANNELS, 0);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 2);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 0);
    EXPECT_EQ((int)client.lastRumble.weakMagnitude, 0);
    for (int i = 0; i < 10; i++) {
        EXPECT(svc.handleHapticAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.rumbleCalls, 2); // steady zero coalesces

    TEST("haptic audio: a sender with neither cap gets nothing");
    EXPECT(!svc.handleHapticAudioFromBackend(serial1, loudLeft.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 2);
    EXPECT_EQ(client.hapticAudioCalls, 0);

    TEST("haptic audio: a steady level is refreshed before the client's timer runs out");
    const auto steady = hapticPcm(AUDIO_FRAME_SAMPLES, 16000.0, 16000.0);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, steady.data(), AUDIO_FRAME_SAMPLES));
    const int afterFirst = client.rumbleCalls;
    EXPECT_EQ(afterFirst, 3);
    // The same window again, inside the refresh interval: coalesced.
    EXPECT(svc.handleHapticAudioFromBackend(serial0, steady.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, afterFirst);
    std::this_thread::sleep_for(
        std::chrono::milliseconds(satellite::audio::HAPTIC_RUMBLE_REFRESH_MS + 10));
    EXPECT(svc.handleHapticAudioFromBackend(serial0, steady.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, afterFirst + 1); // forced re-send of the same level

    TEST("haptic audio: no codec is needed for the reduction");
    MockViGem vigem2;
    MockClient client2;
    MockLog log2;
    SessionService svc2(vigem2, client2, log2); // no factory
    upsert(svc2, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t s2 = serialOfSlot(svc2, 0);
    EXPECT(svc2.handleHapticAudioFromBackend(s2, loudLeft.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client2.rumbleCalls, 1);
}

static void test_hapticAudio_reductionReWindowsPartialBatches() {
    TEST("haptic audio: the reduction sees whole 20 ms windows however the backend batches");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    const auto pcm = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    const size_t half = AUDIO_FRAME_SAMPLES / 2;
    EXPECT(svc.handleHapticAudioFromBackend(serial0, pcm.data(), half));
    EXPECT_EQ(client.rumbleCalls, 0); // short of a window
    EXPECT(
        svc.handleHapticAudioFromBackend(serial0, pcm.data() + half * AUDIO_HAPTIC_CHANNELS, half));
    EXPECT_EQ(client.rumbleCalls, 1);

    // Three identical windows in one batch: three reductions, one packet,
    // because the level does not change after the first (and the refresh
    // interval has not passed).
    std::vector<int16_t> three;
    for (int i = 0; i < 3; i++) {
        const auto w = hapticPcm(AUDIO_FRAME_SAMPLES, 4000.0, 4000.0, 0);
        three.insert(three.end(), w.begin(), w.end());
    }
    EXPECT(svc.handleHapticAudioFromBackend(serial0, three.data(),
                                            3 * static_cast<size_t>(AUDIO_FRAME_SAMPLES)));
    EXPECT_EQ(client.rumbleCalls, 2);
}

static void test_hapticAudio_mixesWithHidRumbleByMax() {
    TEST("haptic reduction and HID rumble mix per motor by MAX; neither cancels the other");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial0 = serialOfSlot(svc, 0);

    // The game holds plain rumble on the strong motor.
    RumbleReport hid{};
    hid.strongMagnitude = 30000;
    hid.weakMagnitude = 0;
    vigem.fireRumble(serial0, hid);
    EXPECT_EQ(client.rumbleCalls, 1);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 30000);
    EXPECT_EQ(client.lastRumble.durationMs, RUMBLE_WIRE_DURATION_MS);

    // A haptic burst louder on the weak side, quieter on the strong side.
    const auto burst = hapticPcm(AUDIO_FRAME_SAMPLES, 4000.0, 32767.0);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, burst.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 2);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 30000); // HID wins on strong
    EXPECT(client.lastRumble.weakMagnitude > 60000);          // haptics win on weak
    // HID contributes, so the mixed value keeps HID's long duration: the
    // held rumble must outlive the burst.
    EXPECT_EQ(client.lastRumble.durationMs, RUMBLE_WIRE_DURATION_MS);

    // The burst ends: back to exactly the HID level, in one packet.
    const std::vector<int16_t> silence(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_HAPTIC_CHANNELS, 0);
    EXPECT(svc.handleHapticAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 3);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 30000);
    EXPECT_EQ((int)client.lastRumble.weakMagnitude, 0);

    TEST("a HID update while haptics are live mixes the live level in");
    EXPECT(svc.handleHapticAudioFromBackend(serial0, burst.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 4);
    hid.strongMagnitude = 0;
    vigem.fireRumble(serial0, hid); // game releases its motor
    EXPECT_EQ(client.rumbleCalls, 5);
    EXPECT(client.lastRumble.strongMagnitude > 0);   // the burst's strong lane remains
    EXPECT(client.lastRumble.weakMagnitude > 60000); // and its weak lane

    TEST("an expired haptic level is not mixed into a later HID update");
    std::this_thread::sleep_for(
        std::chrono::milliseconds(satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS + 20));
    hid.strongMagnitude = 12000;
    vigem.fireRumble(serial0, hid);
    EXPECT_EQ(client.rumbleCalls, 6);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 12000);
    EXPECT_EQ((int)client.lastRumble.weakMagnitude, 0);
}

static void test_hapticAudio_policyOffStopsBothRenderings() {
    TEST("audio policy: haptics off stops the waveform AND the reduction");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    svc.setAudioPolicy(ControllerAudioPolicy{true, true, true});

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_HAPTIC_AUDIO),
                 makeDesc(1, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);
    const auto pcm = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);

    EXPECT(svc.handleHapticAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT(svc.handleHapticAudioFromBackend(serial1, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 1);
    EXPECT_EQ(client.rumbleCalls, 1);

    svc.setAudioPolicy(ControllerAudioPolicy{true, true, false});
    EXPECT(!svc.handleHapticAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleHapticAudioFromBackend(serial1, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 1);
    EXPECT_EQ(client.rumbleCalls, 1);

    TEST("audio policy: the speaker lane is untouched by the haptics switch");
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_HAPTIC_AUDIO | CAP_SPEAKER)});
    const uint32_t serial0b = serialOfSlot(svc, 0);
    const auto spk = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(serial0b, spk.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 1);

    svc.setAudioPolicy(ControllerAudioPolicy{true, true, true});
    EXPECT(svc.handleHapticAudioFromBackend(serial0b, pcm.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 2);
}

static void test_hapticAudio_independentOfSpeakerSwitch() {
    TEST("audio policy: controllerAudioSpeaker=false with controllerAudioHaptics=true still "
         "delivers MSG_HAPTIC_AUDIO and rumble fallback");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    svc.setAudioPolicy(ControllerAudioPolicy{true, /*speaker=*/false, /*haptics=*/true});

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER | CAP_HAPTIC_AUDIO),
                 makeDesc(1, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);
    const auto spk = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    const auto hap = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);

    // Speaker lane is blocked when controllerAudioSpeaker=false.
    EXPECT(!svc.handleSpeakerAudioFromBackend(serial0, spk.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 0);

    // Haptic waveform AND rumble fallback both deliver independently of speaker!
    EXPECT(svc.handleHapticAudioFromBackend(serial0, hap.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.hapticAudioCalls, 1);
    EXPECT(svc.handleHapticAudioFromBackend(serial1, hap.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 1);
}

static void test_mouseControl_disabledByHostAndLiveCutoff() {
    TEST("hostFeatures: allowMouseControl=false denies with disabledByHost (distinct from "
         "notSupported) and live toggle cuts off injection and releases held buttons");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    svc.setAllowMouseControl(false);
    const auto denied = upsert(svc, {}, "dev1", "D", /*mouseControl=*/true);
    EXPECT(!denied.mouseControlGranted);
    EXPECT_EQ(denied.mouseControlDenyReason, std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST));

    // When backend itself lacks relative mouse support, notSupported wins.
    vigem.supportsRelativeMouseVal = false;
    const auto unsup = upsert(svc, {}, "dev2", "Mac", /*mouseControl=*/true);
    EXPECT(!unsup.mouseControlGranted);
    EXPECT_EQ(unsup.mouseControlDenyReason, std::string(HOST_FEATURE_DENY_NOT_SUPPORTED));
    vigem.supportsRelativeMouseVal = true;

    // Re-enable, open session with mouse grant, hold button via MSG_POINTER, then flip off live.
    svc.setAllowMouseControl(true);
    const auto live = upsert(svc, {}, "dev1", "D", /*mouseControl=*/true);
    EXPECT(live.mouseControlGranted);
    EXPECT(svc.handlePointerData(live.token, mkTouch(true, 1, 0, 0, 1000, /*button=*/true)));
    EXPECT(svc.drainPointerForTest());
    EXPECT(vigem.lastMouseButton);

    svc.setAllowMouseControl(false);
    svc.drainPointerForTest();
    EXPECT(!vigem.lastMouseButton); // held button released immediately
    const int callsAtCutoff = vigem.submitRelativeMouseCalls;
    EXPECT(!svc.handlePointerData(live.token, mkTouch(true, 1, 500, 500, 1016, /*button=*/true)));
    svc.drainPointerForTest();
    EXPECT_EQ(vigem.submitRelativeMouseCalls, callsAtCutoff);

    const auto view = svc.getSessionView(live.connectionId, "dev1");
    EXPECT(view.found);
    EXPECT(!view.mouseControlGranted);
    EXPECT_EQ(view.mouseControlDenyReason, std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST));
}

static void test_mouseControl_snapshotReflectsLivePolicy() {
    TEST("hostFeatures: connection snapshot flips mouseControlGranted immediately when "
         "allowMouseControl is toggled off");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto live = upsert(svc, {}, "dev1", "D", /*mouseControl=*/true);
    EXPECT(live.mouseControlGranted);

    auto snapOn = svc.getConnectionsSnapshot();
    EXPECT_EQ(snapOn.connections.size(), static_cast<size_t>(1));
    EXPECT(snapOn.connections[0].mouseControlGranted);

    svc.setAllowMouseControl(false);
    auto snapOff = svc.getConnectionsSnapshot();
    EXPECT_EQ(snapOff.connections.size(), static_cast<size_t>(1));
    EXPECT(!snapOff.connections[0].mouseControlGranted);

    svc.setAllowMouseControl(true);
    auto snapRestored = svc.getConnectionsSnapshot();
    EXPECT_EQ(snapRestored.connections.size(), static_cast<size_t>(1));
    EXPECT(snapRestored.connections[0].mouseControlGranted);
}

static void test_pointer_v5_zeroControllerSession() {
    TEST("MSG_POINTER (0x0016): session-scoped pointer works with 0 bound controllers and "
         "releases buttons on close/rotation/revocation");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto s1 = upsert(svc, {}, "v5-dev", "Phone", /*mouseControl=*/true);
    EXPECT(s1.ok);
    EXPECT(s1.mouseControlGranted);
    EXPECT_EQ(svc.totalActiveControllers(), 0);

    // Anchor + move + click + scroll with 0 controllers bound.
    EXPECT(svc.handlePointerData(s1.token, mkTouch(true, 1, 0, 0, 1000, /*button=*/true)));
    EXPECT(svc.drainPointerForTest());
    EXPECT(vigem.lastMouseButton);

    TouchpadReport move = mkTouch(true, 1, 600, 300, 1016, /*button=*/true);
    move.rightPressed = true;
    move.scrollV = 120;
    EXPECT(svc.handlePointerData(s1.token, move));
    EXPECT(svc.drainPointerForTest());
    EXPECT(vigem.lastMouseDx > 0);
    EXPECT(vigem.lastMouseDy > 0);
    EXPECT(vigem.lastMouseButton);
    EXPECT(vigem.lastMouseRight);
    EXPECT_EQ(vigem.lastMouseWheel, 120);

    // Rotation re-anchors gesture and releases buttons.
    const auto s2 = upsert(svc, {}, "v5-dev", "Phone", /*mouseControl=*/true);
    svc.drainPointerForTest();
    EXPECT(!vigem.lastMouseButton);
    EXPECT(!vigem.lastMouseRight);
    EXPECT(svc.handlePointerData(s2.token, mkTouch(true, 1, 30000, 30000, 1020)));
    EXPECT(svc.drainPointerForTest());
    EXPECT_EQ(vigem.lastMouseDx, 0);
    EXPECT_EQ(vigem.lastMouseDy, 0);

    // Closing the session releases buttons.
    EXPECT(svc.handlePointerData(s2.token, mkTouch(true, 1, 0, 0, 1030, /*button=*/true)));
    EXPECT(svc.drainPointerForTest());
    EXPECT(vigem.lastMouseButton);
    EXPECT_EQ(svc.closeSessionById(s2.connectionId, "v5-dev", CLOSE_REASON_KICKED, false), 0);
    svc.drainPointerForTest();
    EXPECT(!vigem.lastMouseButton);
}

static void test_pointer_refused_edgeTriggeredAndRateLimited() {
    TEST("MSG_POINTER_REFUSED (0x0017): edge-triggered 0->1, rate-limited 2s resend, 1->0 clear, "
         "and silent on v4 sessions");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const auto v5 = upsert(svc, {}, "v5-uipi", "PhoneV5", /*mouseControl=*/true);
    EXPECT(v5.ok);

    // Anchor frame (dx=dy=0, no buttons): no refusal triggered yet.
    vigem.submitRelativeMouseReturnVal = false;
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 0, 0, 1000)));
    svc.drainPointerForTest();
    EXPECT(client.snapshotPointerRefused().empty());

    // First refused move -> emits ACTIVE (1) immediately.
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 500, 500, 1016)));
    svc.drainPointerForTest();
    auto events = client.snapshotPointerRefused();
    EXPECT_EQ(events.size(), size_t{1});
    if (events.size() == 1) {
        EXPECT_EQ(events[0].first, v5.token);
        EXPECT_EQ((int)events[0].second, (int)POINTER_REFUSED_ACTIVE);
    }

    // Immediate subsequent refused frames inside 2s window do NOT spam.
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 1000, 1000, 1032)));
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 1500, 1500, 1048)));
    svc.drainPointerForTest();
    EXPECT_EQ(client.snapshotPointerRefused().size(), size_t{1});

    // After POINTER_REFUSED_RESEND_INTERVAL_SEC (2s), next refused frame resends ACTIVE (1).
    svc.backdatePointerRefusalNotifyForTest(v5.token, POINTER_REFUSED_RESEND_INTERVAL_SEC + 1);
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 2000, 2000, 1064)));
    svc.drainPointerForTest();
    events = client.snapshotPointerRefused();
    EXPECT_EQ(events.size(), size_t{2});
    if (events.size() == 2) EXPECT_EQ((int)events[1].second, (int)POINTER_REFUSED_ACTIVE);

    // First accepted frame after refusal -> emits CLEARED (0) once.
    vigem.submitRelativeMouseReturnVal = true;
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 2500, 2500, 1080)));
    svc.drainPointerForTest();
    events = client.snapshotPointerRefused();
    EXPECT_EQ(events.size(), size_t{3});
    if (events.size() == 3) EXPECT_EQ((int)events[2].second, (int)POINTER_REFUSED_CLEARED);

    // Further accepted frames do not re-emit CLEARED.
    EXPECT(svc.handlePointerData(v5.token, mkTouch(true, 1, 3000, 3000, 1096)));
    svc.drainPointerForTest();
    EXPECT_EQ(client.snapshotPointerRefused().size(), size_t{3});

    // Protocol v4 session never receives MSG_POINTER_REFUSED (backwards compatibility).
    CryptoKey k4 = {};
    const auto v4 = svc.upsertSession("v4-uipi", "PhoneV4", "192.168.1.55", k4,
                                      {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)},
                                      /*requestMouseControl=*/true,
                                      /*protocolVersion=*/4);
    vigem.submitRelativeMouseReturnVal = false;
    routeTouch(svc, v4.token, 0, mkTouch(true, 1, 0, 0, 1000));
    routeTouch(svc, v4.token, 0, mkTouch(true, 1, 500, 500, 1016));
    EXPECT_EQ(client.snapshotPointerRefused().size(), size_t{3});
}

static void test_hapticAudio_countersTrackBothRenderings() {
    TEST("audio counters: the haptic lane reports sent, suppressed and reduced separately");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_HAPTIC_AUDIO),
                 makeDesc(1, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const uint32_t serial1 = serialOfSlot(svc, 1);
    const auto pcm = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    const std::vector<int16_t> silence(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_HAPTIC_CHANNELS, 0);

    for (int i = 0; i < 4; i++) {
        EXPECT(svc.handleHapticAudioFromBackend(serial0, pcm.data(), AUDIO_FRAME_SAMPLES));
    }
    for (int i = 0; i < 6; i++) {
        EXPECT(svc.handleHapticAudioFromBackend(serial0, silence.data(), AUDIO_FRAME_SAMPLES));
    }
    for (int i = 0; i < 5; i++) {
        EXPECT(svc.handleHapticAudioFromBackend(serial1, pcm.data(), AUDIO_FRAME_SAMPLES));
    }
    const AudioStreamCounts c = svc.audioCounts();
    EXPECT_EQ(c.hapticSent, uint64_t{4});
    EXPECT_EQ(c.hapticSilenceSuppressed, uint64_t{6});
    EXPECT_EQ(c.hapticEncodeFailed, uint64_t{0});
    EXPECT_EQ(c.hapticReducedToRumble, uint64_t{5});
    // The speaker lane never moved.
    EXPECT_EQ(c.speakerSent, uint64_t{0});
    EXPECT_EQ(c.speakerSilenceSuppressed, uint64_t{0});
}

// ---- rumble: the host owns the motor's lifetime ------------------------------
//
// A rumble packet runs the client's motors for durMs and then stops, so a
// level the game keeps writing has to be re-sent inside that window, and a
// level whose source went away has to be stopped explicitly. Both are the
// maintenance tick's job (SessionService::refreshRumble); the receive path
// only coalesces while the client can still be running the last command.

class EncodeLockProbe {
  public:
    void watch(SessionService* svc) { svc_ = svc; }

    void probe() {
        if (svc_ == nullptr) return;
        auto done = std::make_shared<std::atomic<bool>>(false);
        SessionService* svc = svc_;
        std::thread probe([svc, done] {
            svc->activeSessionCount();
            done->store(true);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (!done->load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        encodes_++;
        if (!done->load()) encodesUnderLock_++;
        probes_.push_back(std::move(probe));
    }

    void finish() {
        for (std::thread& t : probes_) t.join();
        probes_.clear();
    }

    int encodes() const { return encodes_; }
    int encodesUnderLock() const { return encodesUnderLock_; }

  private:
    SessionService* svc_ = nullptr;
    std::vector<std::thread> probes_;
    int encodes_ = 0;
    int encodesUnderLock_ = 0;
};

struct ProbingCodecs : IAudioCodecFactory {
    satellite::audio::OpusCodecFactory real;
    EncodeLockProbe probe;

    struct Probing : IAudioEncoder {
        std::unique_ptr<IAudioEncoder> inner;
        EncodeLockProbe& probe;
        Probing(std::unique_ptr<IAudioEncoder> encoder, EncodeLockProbe& p)
            : inner(std::move(encoder)), probe(p) {}
        size_t encode(const int16_t* pcm, size_t frames, uint8_t* out, size_t maxOut) override {
            probe.probe();
            return inner->encode(pcm, frames, out, maxOut);
        }
    };

    std::unique_ptr<IAudioDecoder> makeMicDecoder() override { return real.makeMicDecoder(); }
    std::unique_ptr<IAudioEncoder> makeSpeakerEncoder() override {
        auto encoder = real.makeSpeakerEncoder();
        if (!encoder) return nullptr;
        return std::make_unique<Probing>(std::move(encoder), probe);
    }
    std::unique_ptr<IAudioEncoder> makeHapticEncoder() override {
        auto encoder = real.makeHapticEncoder();
        if (!encoder) return nullptr;
        return std::make_unique<Probing>(std::move(encoder), probe);
    }
};

static void test_audioLanes_encodeOutsideTheServiceLock() {
    TEST("audio lanes: the speaker and haptic encoders run with the service lock free");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    ProbingCodecs codecs;
    SessionService svc(vigem, client, log, {}, &codecs);
    codecs.probe.watch(&svc);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER | CAP_HAPTIC_AUDIO)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const auto spk = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    const auto hap = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    for (int i = 0; i < 3; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(serial0, spk.data(), AUDIO_FRAME_SAMPLES));
        EXPECT(svc.handleHapticAudioFromBackend(serial0, hap.data(), AUDIO_FRAME_SAMPLES));
    }
    codecs.probe.finish();
    EXPECT_EQ(codecs.probe.encodes(), 6);
    EXPECT_EQ(codecs.probe.encodesUnderLock(), 0);
    EXPECT_EQ(client.speakerAudioCalls, 3);
    EXPECT_EQ(client.hapticAudioCalls, 3);
}

static void test_audioLanes_neverDropForTheServiceLock() {
    TEST("audio lanes: speaker and haptic frames go out while another thread holds mtx_");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_SPEAKER | CAP_HAPTIC_AUDIO)});
    const uint32_t serial0 = serialOfSlot(svc, 0);
    const auto spk = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    const auto hap = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    bool speaker = false;
    bool haptic = false;
    EXPECT(finishesWhileServiceLockHeld(svc, client, [&] {
        speaker = svc.handleSpeakerAudioFromBackend(serial0, spk.data(), AUDIO_FRAME_SAMPLES);
        haptic = svc.handleHapticAudioFromBackend(serial0, hap.data(), AUDIO_FRAME_SAMPLES);
    }));
    EXPECT(speaker);
    EXPECT(haptic);
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT_EQ(client.hapticAudioCalls, 1);
    const AudioStreamCounts counts = svc.audioCounts();
    EXPECT_EQ(counts.speakerLockContended, uint64_t{0});
    EXPECT_EQ(counts.hapticLockContended, uint64_t{0});
}

static void test_audioLanes_followASerialToItsNextSession() {
    TEST("audio lanes: a serial that moves to another session sends there, numbered from 0");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    const uint16_t caps = CAP_SPEAKER | CAP_HAPTIC_AUDIO;
    const auto first = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, caps)});
    const uint32_t moving = serialOfSlot(svc, 0);
    const auto spk = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    const auto hap = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    for (int i = 0; i < 3; i++) {
        EXPECT(svc.handleSpeakerAudioFromBackend(moving, spk.data(), AUDIO_FRAME_SAMPLES));
        EXPECT(svc.handleHapticAudioFromBackend(moving, hap.data(), AUDIO_FRAME_SAMPLES));
    }
    EXPECT_EQ(client.lastSpeakerAudioConnToken, first.token);
    EXPECT_EQ(client.lastHapticAudioConnToken, first.token);
    const size_t half = AUDIO_FRAME_SAMPLES / 2;
    EXPECT(svc.handleSpeakerAudioFromBackend(moving, spk.data(), half));
    EXPECT(svc.handleHapticAudioFromBackend(moving, hap.data(), half));

    TEST("audio lanes: a removed pad's serial takes no audio");
    upsert(svc, {});
    EXPECT(!svc.handleSpeakerAudioFromBackend(moving, spk.data(), AUDIO_FRAME_SAMPLES));
    EXPECT(!svc.handleHapticAudioFromBackend(moving, hap.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.speakerAudioCalls, 3);
    EXPECT_EQ(client.hapticAudioCalls, 3);

    TEST("audio lanes: the new owner gets the serial's audio with none of the old lane's state");
    std::vector<ControllerDescriptor> everySerial;
    everySerial.reserve(MAX_BACKEND_CONTROLLERS);
    for (uint8_t idx = 0; idx < MAX_BACKEND_CONTROLLERS; idx++) {
        everySerial.push_back(makeDesc(idx, CONTROLLER_TYPE_DUALSENSE, caps));
    }
    const auto second = upsert(svc, everySerial, "devB", "B");
    int movedIdx = -1;
    for (uint8_t idx = 0; idx < MAX_BACKEND_CONTROLLERS; idx++) {
        PadInfo pad{};
        EXPECT(snapshotPad(svc, "devB", idx, pad));
        if (pad.serial == moving) movedIdx = idx;
    }
    EXPECT(movedIdx >= 0);
    EXPECT(svc.handleSpeakerAudioFromBackend(moving, spk.data(), half));
    EXPECT(svc.handleHapticAudioFromBackend(moving, hap.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 3);
    EXPECT_EQ(client.hapticAudioCalls, 3);
    EXPECT(svc.handleSpeakerAudioFromBackend(moving, spk.data(), half));
    EXPECT(svc.handleHapticAudioFromBackend(moving, hap.data(), half));
    EXPECT_EQ(client.speakerAudioCalls, 4);
    EXPECT_EQ(client.hapticAudioCalls, 4);
    EXPECT_EQ(client.lastSpeakerAudioConnToken, second.token);
    EXPECT_EQ(client.lastHapticAudioConnToken, second.token);
    EXPECT_EQ((int)client.lastSpeakerAudioCtrlIdx, movedIdx);
    EXPECT_EQ((int)client.lastHapticAudioCtrlIdx, movedIdx);
    EXPECT_EQ((int)client.lastSpeakerAudioSeq, 0);
    EXPECT_EQ((int)client.lastHapticAudioSeq, 0);
}

static void test_rumble_heldLevelIsRefreshedBeforeTheClientStops() {
    TEST("rumble: a held HID level is re-sent every RUMBLE_REFRESH_MS, unchanged");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial = serialOfSlot(svc, 0);

    RumbleReport rr{};
    rr.strongMagnitude = 20000;
    vigem.fireRumble(serial, rr);
    EXPECT_EQ(client.rumbleCalls, 1);
    // Inside the refresh interval the tick sends nothing.
    EXPECT_EQ(svc.refreshRumble(), 0);
    EXPECT_EQ(client.rumbleCalls, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(RUMBLE_REFRESH_MS + 10));
    EXPECT_EQ(svc.refreshRumble(), 1);
    EXPECT_EQ(client.rumbleCalls, 2);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 20000);
    EXPECT_EQ(client.lastRumble.durationMs, RUMBLE_WIRE_DURATION_MS);

    TEST("rumble: the game's zero ends the refreshes");
    rr.strongMagnitude = 0;
    vigem.fireRumble(serial, rr);
    EXPECT_EQ(client.rumbleCalls, 3);
    std::this_thread::sleep_for(std::chrono::milliseconds(RUMBLE_REFRESH_MS + 10));
    EXPECT_EQ(svc.refreshRumble(), 0);
    EXPECT_EQ(client.rumbleCalls, 3);
}

static void test_rumble_coalesceNeverOutlivesTheClientsCommand() {
    TEST("rumble: an identical level after the last command expired is sent again");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial = serialOfSlot(svc, 0);

    // A haptic-only level: short duration, no HID source to refresh it.
    const auto burst = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    EXPECT(svc.handleHapticAudioFromBackend(serial, burst.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 1);
    const RumbleReport level = client.lastRumble;
    EXPECT_EQ(level.durationMs, satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS);

    // The client's motors have stopped by now. The game then holds exactly
    // that level through HID: same magnitudes as the cache, but the cache is
    // no longer what the client is doing, so it must go out.
    std::this_thread::sleep_for(
        std::chrono::milliseconds(satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS + 20));
    RumbleReport hid{};
    hid.strongMagnitude = level.strongMagnitude;
    hid.weakMagnitude = level.weakMagnitude;
    vigem.fireRumble(serial, hid);
    EXPECT_EQ(client.rumbleCalls, 2);
    EXPECT_EQ(client.lastRumble.durationMs, RUMBLE_WIRE_DURATION_MS);
}

static void test_rumble_hapticStreamThatEndsIsStoppedByTheHost() {
    TEST("rumble: a haptic-only level whose stream ended gets an explicit stop from the tick");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const uint32_t serial = serialOfSlot(svc, 0);

    const auto burst = hapticPcm(AUDIO_FRAME_SAMPLES, 20000.0, 20000.0);
    EXPECT(svc.handleHapticAudioFromBackend(serial, burst.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 1);
    // While the level is live the tick leaves it alone (the stream is its
    // own refresh).
    EXPECT_EQ(svc.refreshRumble(), 0);
    std::this_thread::sleep_for(
        std::chrono::milliseconds(satellite::audio::HAPTIC_RUMBLE_WIRE_DURATION_MS + 20));
    // The stream stopped without a silent window: the tick sends the zero,
    // once. A Direct pad, whose motors run until the next write, needs this.
    EXPECT_EQ(svc.refreshRumble(), 1);
    EXPECT_EQ(client.rumbleCalls, 2);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 0);
    EXPECT_EQ((int)client.lastRumble.weakMagnitude, 0);
    EXPECT_EQ(svc.refreshRumble(), 0);
    EXPECT_EQ(client.rumbleCalls, 2);

    TEST("rumble: a haptic level under a held HID level expires back to the HID level");
    RumbleReport hid{};
    hid.strongMagnitude = 12000;
    vigem.fireRumble(serial, hid);
    EXPECT_EQ(client.rumbleCalls, 3);
    EXPECT(svc.handleHapticAudioFromBackend(serial, burst.data(), AUDIO_FRAME_SAMPLES));
    EXPECT_EQ(client.rumbleCalls, 4);
    EXPECT(client.lastRumble.strongMagnitude > 12000);
    std::this_thread::sleep_for(std::chrono::milliseconds(RUMBLE_REFRESH_MS + 10));
    // The tick's refresh of the held HID level now mixes an expired haptic
    // level out: the client is back to what the game holds.
    EXPECT_EQ(svc.refreshRumble(), 1);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 12000);
    EXPECT_EQ((int)client.lastRumble.weakMagnitude, 0);
}

static void test_audioBackendCallbacks_neverDropUnderTheServiceLock() {
    TEST("mic LED / speaker: callbacks fired while mtx_ is held are delivered, never dropped");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    satellite::audio::OpusCodecFactory codecs;
    SessionService svc(vigem, client, log, {}, &codecs);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_MIC | CAP_SPEAKER)}, "devA", "A");
    const uint32_t serialA = vigem.pluggedSerials.back();
    auto rB = upsert(svc, {}, "devB", "B");

    const auto pcm = speakerPcm(AUDIO_FRAME_SAMPLES, 0);
    std::atomic<bool> speakerSent{false};
    std::atomic<bool> speakerBeforeRelease{false};
    std::thread worker;
    client.onSessionClose = [&] {
        worker = std::thread([&] {
            speakerSent.store(
                svc.handleSpeakerAudioFromBackend(serialA, pcm.data(), AUDIO_FRAME_SAMPLES));
            vigem.fireMicLed(serialA, MIC_LED_STATE_ON);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!speakerSent.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        speakerBeforeRelease.store(speakerSent.load());
    };
    svc.closeSessionById(rB.connectionId, "", CLOSE_REASON_KICKED, /*notify=*/true);
    client.onSessionClose = nullptr;
    worker.join();
    EXPECT(speakerBeforeRelease.load());
    EXPECT_EQ(client.speakerAudioCalls, 1);
    EXPECT_EQ(client.micLedCalls, 1);
    const AudioStreamCounts counts = svc.audioCounts();
    EXPECT_EQ(counts.speakerLockContended, uint64_t{0});
    EXPECT_EQ(counts.speakerSent, uint64_t{1});

    TEST("mic LED: the coalesce cache took the delivered state, so a repeat stays quiet");
    vigem.fireMicLed(serialA, MIC_LED_STATE_ON);
    EXPECT_EQ(client.micLedCalls, 1);
}

static void test_feedback_replugResetsCoalesce() {
    TEST("replug: trigger/LED coalesce state resets, so the same value re-forwards");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    const uint16_t caps = bits::low16(bits::u32(CAP_TRIGGER_EFFECTS) | CAP_PLAYER_LEDS | CAP_MIC);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, caps)});
    uint32_t serial = vigem.pluggedSerials.back();
    const TriggerEffectsReport fx = makeTriggerEffects(0x21, 0x26);
    vigem.fireTriggerEffects(serial, fx);
    vigem.firePlayerLeds(serial, 0x1F);
    vigem.fireMicLed(serial, MIC_LED_STATE_ON);
    EXPECT_EQ(client.triggerEffectsCalls, 1);
    EXPECT_EQ(client.playerLedsCalls, 1);
    EXPECT_EQ(client.micLedCalls, 1);

    // Identity change forces a replug; the fresh pad must not have the old
    // values suppressed as "same as last".
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, caps)});
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, caps)});
    uint32_t serial2 = vigem.pluggedSerials.back();
    vigem.fireTriggerEffects(serial2, fx);
    vigem.firePlayerLeds(serial2, 0x1F);
    vigem.fireMicLed(serial2, MIC_LED_STATE_ON);
    EXPECT_EQ(client.triggerEffectsCalls, 2);
    EXPECT_EQ(client.playerLedsCalls, 2);
    EXPECT_EQ(client.micLedCalls, 2);
}

static void test_backendCallbacks_waitForTheServiceLockAndDeliver() {
    TEST("rumble/lightbar: callbacks fired while mtx_ is held deliver lock-free without waiting");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE | CAP_LIGHTBAR)}, "devA", "A");
    uint32_t serialA = vigem.pluggedSerials.back();
    auto rB = upsert(svc, {}, "devB", "B");

    RumbleReport rr{};
    rr.strongMagnitude = 1000;
    std::atomic<bool> delivered{false};
    std::atomic<bool> deliveredBeforeRelease{false};
    std::thread worker;
    client.onSessionClose = [&] {
        worker = std::thread([&] {
            vigem.fireRumble(serialA, rr);
            vigem.fireLightbar(serialA, 1, 2, 3);
            delivered.store(true);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (!delivered.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        deliveredBeforeRelease.store(delivered.load());
    };
    svc.closeSessionById(rB.connectionId, "", CLOSE_REASON_KICKED, /*notify=*/true);
    client.onSessionClose = nullptr;
    worker.join();
    EXPECT(deliveredBeforeRelease.load());
    EXPECT_EQ(client.rumbleCalls, 1);
    EXPECT_EQ(client.lightbarCalls, 1);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 1000);

    TEST("rumble/lightbar: the delivered values coalesce like any other");
    vigem.fireRumble(serialA, rr);
    vigem.fireLightbar(serialA, 1, 2, 3);
    EXPECT_EQ(client.rumbleCalls, 1);
    EXPECT_EQ(client.lightbarCalls, 1);
}

// ---- feedback state once a session's client can be reached ------------------

static constexpr uint32_t CLIENT_IPV4_NBO = 0x0100007f;
static constexpr uint16_t CLIENT_PORT = 5555;
static constexpr uint16_t ALL_STATE_CAPS =
    bits::low16(bits::u32(CAP_LIGHTBAR) | CAP_TRIGGER_EFFECTS | CAP_PLAYER_LEDS | CAP_MIC);

// One DualSense slot whose game set every feedback state while the first
// session's client was reachable, so each state reached it once.
struct LitPadSession {
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc{vigem, client, log};
    SessionUpsertResult first;
    uint32_t serial = 0;
    TriggerEffectsReport triggerEffects = makeTriggerEffects(0x21, 0x26);

    explicit LitPadSession(uint16_t caps = ALL_STATE_CAPS) {
        first = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, caps)});
        serial = serialOfSlot(svc, 0);
        svc.updatePostDecryptV4(first.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
        vigem.fireLightbar(serial, 10, 20, 30);
        vigem.fireTriggerEffects(serial, triggerEffects);
        vigem.firePlayerLeds(serial, 0x04);
        vigem.fireMicLed(serial, MIC_LED_STATE_ON);
    }

    // The client came back (a relaunch): the same device PUTs again, and the
    // session rotates in place with its pads kept.
    SessionUpsertResult rePut(uint8_t type = CONTROLLER_TYPE_DUALSENSE,
                              uint16_t caps = ALL_STATE_CAPS) {
        return upsert(svc, {makeDesc(0, type, caps)});
    }
};

static void test_feedbackState_rotatedSessionGetsTheLightbarAgain() {
    TEST("rotate: the new session's first datagram brings the pad's light bar colour back");
    LitPadSession pad;
    EXPECT_EQ(pad.client.deliveredLightbars, 1);

    const auto second = pad.rePut();
    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredLightbars, 2);
    EXPECT_EQ(pad.client.lastLightbarConnToken, second.token);
    EXPECT_EQ((int)pad.client.lastLightbarR, 10);
    EXPECT_EQ((int)pad.client.lastLightbarG, 20);
    EXPECT_EQ((int)pad.client.lastLightbarB, 30);
}

static void test_feedbackState_rotatedSessionGetsTriggerEffectsAndPlayerLedsAgain() {
    TEST("rotate: trigger effects and player LEDs come back with the colour");
    LitPadSession pad;

    const auto second = pad.rePut();
    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredTriggerEffects, 2);
    EXPECT_EQ(pad.client.lastTriggerEffectsConnToken, second.token);
    EXPECT((pad.client.lastTriggerEffects == pad.triggerEffects));
    EXPECT_EQ(pad.client.deliveredPlayerLeds, 2);
    EXPECT_EQ(pad.client.lastPlayerLedsConnToken, second.token);
    EXPECT_EQ((int)pad.client.lastPlayerLeds, 0x04);
}

static void test_feedbackState_micLampIsNotReplayedSinceItAlsoMutesTheMicrophone() {
    TEST("rotate: the mic lamp is not sent again: on a client it also mutes the pad's microphone, "
         "and a replay would undo the user's own unmute");
    LitPadSession pad;
    EXPECT_EQ(pad.client.deliveredMicLeds, 1);

    const auto second = pad.rePut();
    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredMicLeds, 1);
    EXPECT_EQ(pad.client.micLedCalls, 1);
}

static void test_feedbackState_rumbleIsNotReplayed() {
    TEST("rotate: a rumble command is not sent again by the new session's first datagram");
    LitPadSession pad(ALL_STATE_CAPS | CAP_RUMBLE);
    RumbleReport held{};
    held.strongMagnitude = 1000;
    pad.vigem.fireRumble(pad.serial, held);
    EXPECT_EQ(pad.client.rumbleCalls, 1);

    const auto second = pad.rePut(CONTROLLER_TYPE_DUALSENSE, ALL_STATE_CAPS | CAP_RUMBLE);
    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    const int heldRefreshes = pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.rumbleCalls, 1 + heldRefreshes);
}

static void test_feedbackState_freshSessionGetsWhatWasSetBeforeItsFirstDatagram() {
    TEST("fresh session: a colour set before its first datagram arrives with that datagram");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_LIGHTBAR)});
    vigem.fireLightbar(serialOfSlot(svc, 0), 10, 20, 30);
    EXPECT_EQ(client.deliveredLightbars, 0);

    svc.updatePostDecryptV4(r.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    svc.refreshRumble();

    EXPECT_EQ(client.deliveredLightbars, 1);
    EXPECT_EQ((int)client.lastLightbarR, 10);
}

static void test_feedbackState_onlyTheFirstDatagramResends() {
    TEST("rotate: datagrams after the first send no state again");
    LitPadSession pad;
    const auto second = pad.rePut();
    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();
    const int lightbarsAfterFirst = pad.client.lightbarCalls;
    const int playerLedsAfterFirst = pad.client.playerLedsCalls;

    pad.svc.updatePostDecryptV4(second.token, 2, CLIENT_IPV4_NBO, CLIENT_PORT);
    const InputReport rpt{};
    const bool submitted =
        pad.svc.handleGamepadDataAndUpdate(second.token, 3, CLIENT_IPV4_NBO, CLIENT_PORT, 0, rpt);
    EXPECT(submitted);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.lightbarCalls, lightbarsAfterFirst);
    EXPECT_EQ(pad.client.playerLedsCalls, playerLedsAfterFirst);
}

static void test_feedbackState_firstDatagramCarryingInputResends() {
    TEST("rotate: a first datagram that carries input brings the state back too");
    LitPadSession pad;
    const auto second = pad.rePut();
    const InputReport rpt{};

    const bool submitted =
        pad.svc.handleGamepadDataAndUpdate(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT, 0, rpt);
    pad.svc.refreshRumble();

    EXPECT(submitted);
    EXPECT_EQ(pad.client.deliveredLightbars, 2);
    EXPECT_EQ(pad.client.lastLightbarConnToken, second.token);
}

static void test_feedbackState_firstDatagramByStringAddressResends() {
    TEST("rotate: a first datagram recorded by its string address brings the state back too");
    LitPadSession pad;
    const auto second = pad.rePut();

    pad.svc.updatePostDecrypt(second.token, 1, "127.0.0.1", CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredLightbars, 2);
    EXPECT_EQ(pad.client.lastLightbarConnToken, second.token);
}

static void test_feedbackState_aCapTheRePutDroppedIsNotResent() {
    TEST("rotate: a state whose cap the re-PUT dropped is not sent again");
    LitPadSession pad;
    const auto second = pad.rePut(CONTROLLER_TYPE_DUALSENSE, 0);

    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.lightbarCalls, 1);
    EXPECT_EQ(pad.client.triggerEffectsCalls, 1);
    EXPECT_EQ(pad.client.playerLedsCalls, 1);
}

static constexpr uint16_t CAPS_WITHOUT_TRIGGER_EFFECTS =
    bits::low16(bits::u32(CAP_LIGHTBAR) | CAP_PLAYER_LEDS | CAP_MIC);
static constexpr uint16_t CAPS_WITHOUT_PLAYER_LEDS =
    bits::low16(bits::u32(CAP_LIGHTBAR) | CAP_TRIGGER_EFFECTS | CAP_MIC);

static void test_feedbackState_withoutTheTriggerEffectsCapOnlyTriggerEffectsStayAway() {
    TEST("rotate: a re-PUT without the trigger-effects cap keeps only the trigger effects away");
    LitPadSession pad;
    const auto second = pad.rePut(CONTROLLER_TYPE_DUALSENSE, CAPS_WITHOUT_TRIGGER_EFFECTS);

    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredTriggerEffects, 1);
    EXPECT_EQ(pad.client.deliveredLightbars, 2);
    EXPECT_EQ(pad.client.deliveredPlayerLeds, 2);
}

static void test_feedbackState_withoutThePlayerLedsCapOnlyPlayerLedsStayAway() {
    TEST("rotate: a re-PUT without the player-LED cap keeps only the player LEDs away");
    LitPadSession pad;
    const auto second = pad.rePut(CONTROLLER_TYPE_DUALSENSE, CAPS_WITHOUT_PLAYER_LEDS);

    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredPlayerLeds, 1);
    EXPECT_EQ(pad.client.deliveredLightbars, 2);
    EXPECT_EQ(pad.client.deliveredTriggerEffects, 2);
}

static constexpr uint16_t CAPS_WITHOUT_LIGHTBAR =
    bits::low16(bits::u32(CAP_TRIGGER_EFFECTS) | CAP_PLAYER_LEDS | CAP_MIC);

static void test_feedbackState_aCapTheRePutAddedBringsTheStateSetWhileItWasOff() {
    TEST("rotate: a cap the re-PUT added brings the state the game set while it was off");
    LitPadSession pad(CAPS_WITHOUT_LIGHTBAR);
    EXPECT_EQ(pad.client.lightbarCalls, 0);

    const auto second = pad.rePut(CONTROLLER_TYPE_DUALSENSE, ALL_STATE_CAPS);
    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.deliveredLightbars, 1);
    EXPECT_EQ(pad.client.lastLightbarConnToken, second.token);
    EXPECT_EQ((int)pad.client.lastLightbarR, 10);
    EXPECT_EQ((int)pad.client.lastLightbarG, 20);
    EXPECT_EQ((int)pad.client.lastLightbarB, 30);
}

static void test_feedbackState_aPadTheRePutRepluggedHasNothingToResend() {
    TEST("rotate: a pad the re-PUT replugged has no state to send again");
    LitPadSession pad;
    const auto second = pad.rePut(CONTROLLER_TYPE_PLAYSTATION, ALL_STATE_CAPS);

    pad.svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    pad.svc.refreshRumble();

    EXPECT_EQ(pad.client.lightbarCalls, 1);
    EXPECT_EQ(pad.client.triggerEffectsCalls, 1);
    EXPECT_EQ(pad.client.playerLedsCalls, 1);
}

static void test_feedbackState_aSlotTheRePutDroppedIsNotResent() {
    TEST("rotate: a slot the re-PUT dropped is not sent its old state");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto first = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_LIGHTBAR),
                                    makeDesc(1, CONTROLLER_TYPE_PLAYSTATION, CAP_LIGHTBAR)});
    svc.updatePostDecryptV4(first.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    vigem.fireLightbar(serialOfSlot(svc, 0), 10, 20, 30);
    vigem.fireLightbar(serialOfSlot(svc, 1), 40, 50, 60);
    const auto second = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_LIGHTBAR)});

    svc.updatePostDecryptV4(second.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    svc.refreshRumble();

    EXPECT_EQ(client.deliveredLightbars, 3);
    EXPECT_EQ((int)client.lastLightbarCtrlIdx, 0);
}

static void test_concurrent_upsertCloseSnapshot() {
    TEST("concurrency: upsert vs unpair-close vs snapshot races don't corrupt state");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    std::thread t1([&] {
        for (int i = 0; i < 200; i++) {
            svc.upsertSession("devA", "A", "1.1.1.1", TEST_KEY, {makeDesc(0)}, false);
        }
    });
    std::thread t2([&] {
        for (int i = 0; i < 200; i++) { svc.closeSessionsForDevice("devA", CLOSE_REASON_UNPAIRED); }
    });
    // Only devA is ever upserted, so no snapshot taken mid-race may ever hold
    // more than that one session, however the three threads interleave.
    std::atomic<int> oversized{0};
    std::thread t3([&] {
        for (int i = 0; i < 200; i++) {
            if (svc.getConnectionsSnapshot().connections.size() > 1) oversized++;
        }
    });
    t1.join();
    t2.join();
    t3.join();
    EXPECT_EQ(oversized.load(), 0);
    svc.closeAllSessions();
    EXPECT_EQ(svc.totalActiveControllers(), 0);
    EXPECT_EQ(svc.availableSlots(), 16);
}

static void test_controllerTypeHelpers() {
    TEST("controller type helpers: names, labels, identities, feature surfaces");
    EXPECT_EQ((int)CONTROLLER_TYPE_COUNT, 5);
    EXPECT_EQ((int)CONTROLLER_TYPE_DUALSENSE_EDGE, 4);

    EXPECT_EQ(std::string(controllerTypeName(CONTROLLER_TYPE_XBOX)), std::string("xbox"));
    EXPECT_EQ(std::string(controllerTypeName(CONTROLLER_TYPE_PLAYSTATION)),
              std::string("playstation"));
    EXPECT_EQ(std::string(controllerTypeName(CONTROLLER_TYPE_DUALSENSE)), std::string("dualsense"));
    EXPECT_EQ(std::string(controllerTypeName(CONTROLLER_TYPE_SWITCHPRO)), std::string("switchpro"));
    EXPECT_EQ(std::string(controllerTypeName(CONTROLLER_TYPE_DUALSENSE_EDGE)),
              std::string("dualsenseedge"));
    EXPECT_EQ(std::string(controllerTypeCatalogSlug(CONTROLLER_TYPE_DUALSENSE_EDGE)),
              std::string("dualsenseedge"));
    EXPECT_EQ(std::string(controllerTypeName(255)), std::string("xbox"));

    EXPECT_EQ(std::string(controllerTypeLabel(CONTROLLER_TYPE_XBOX)), std::string("Xbox"));
    EXPECT_EQ(std::string(controllerTypeLabel(CONTROLLER_TYPE_PLAYSTATION)),
              std::string("PlayStation"));
    EXPECT_EQ(std::string(controllerTypeLabel(CONTROLLER_TYPE_DUALSENSE)),
              std::string("DualSense"));
    EXPECT_EQ(std::string(controllerTypeLabel(CONTROLLER_TYPE_SWITCHPRO)),
              std::string("Switch Pro"));
    EXPECT_EQ(std::string(controllerTypeLabel(CONTROLLER_TYPE_DUALSENSE_EDGE)),
              std::string("DualSense Edge"));
    EXPECT_EQ(std::string(controllerTypeLabel(255)), std::string("Xbox"));

    // Materialization identity per type (drives plug/submit selection + the
    // replug-on-change gate). Unknown ids clamp to Xbox.
    EXPECT(controllerIdentity(CONTROLLER_TYPE_XBOX) == GamepadIdentity::Xbox);
    EXPECT(controllerIdentity(CONTROLLER_TYPE_PLAYSTATION) == GamepadIdentity::DS4);
    EXPECT(controllerIdentity(CONTROLLER_TYPE_DUALSENSE) == GamepadIdentity::DualSense);
    EXPECT(controllerIdentity(CONTROLLER_TYPE_SWITCHPRO) == GamepadIdentity::SwitchPro);
    EXPECT(controllerIdentity(CONTROLLER_TYPE_DUALSENSE_EDGE) == GamepadIdentity::DualSenseEdge);
    EXPECT(controllerIdentity(255) == GamepadIdentity::Xbox);

    // Feature surfaces, independent of identity: Switch Pro has an IMU but no
    // touchpad; Xbox has neither.
    EXPECT(!controllerTypeHasMotion(CONTROLLER_TYPE_XBOX));
    EXPECT(controllerTypeHasMotion(CONTROLLER_TYPE_PLAYSTATION));
    EXPECT(controllerTypeHasMotion(CONTROLLER_TYPE_DUALSENSE));
    EXPECT(controllerTypeHasMotion(CONTROLLER_TYPE_SWITCHPRO));
    EXPECT(controllerTypeHasTouchpad(CONTROLLER_TYPE_PLAYSTATION));
    EXPECT(controllerTypeHasTouchpad(CONTROLLER_TYPE_DUALSENSE));
    EXPECT(!controllerTypeHasTouchpad(CONTROLLER_TYPE_XBOX));
    EXPECT(!controllerTypeHasTouchpad(CONTROLLER_TYPE_SWITCHPRO));
    EXPECT(controllerTypeHasMotion(CONTROLLER_TYPE_DUALSENSE_EDGE));
    EXPECT(controllerTypeHasTouchpad(CONTROLLER_TYPE_DUALSENSE_EDGE));
}

static void test_applyResultNames() {
    TEST("apply result names: protocol constants, machine-readable");
    EXPECT_EQ(std::string(applyResultName(APPLY_OK)), std::string("ok"));
    EXPECT_EQ(std::string(applyResultName(APPLY_ERR_NO_SLOTS)), std::string("noSlots"));
    EXPECT_EQ(std::string(applyResultName(APPLY_ERR_PLUGIN_FAIL)), std::string("pluginFailed"));
    EXPECT_EQ(std::string(applyResultName(APPLY_ERR_REPLUG_FAIL)), std::string("replugFailed"));
    EXPECT_EQ(std::string(applyResultName(APPLY_ERR_BACKEND_UNAVAIL)),
              std::string("backendUnavailable"));
    EXPECT_EQ(std::string(applyResultName(APPLY_ERR_INVALID_TYPE)), std::string("invalidType"));
    EXPECT_EQ(std::string(applyResultName(APPLY_ERR_INVALID_INDEX)), std::string("invalidIndex"));
}

static void test_closeReasonNames() {
    TEST("close reason names: protocol constants");
    EXPECT_EQ(std::string(closeReasonName(CLOSE_REASON_SHUTDOWN)), std::string("shutdown"));
    EXPECT_EQ(std::string(closeReasonName(CLOSE_REASON_KICKED)), std::string("kicked"));
    EXPECT_EQ(std::string(closeReasonName(CLOSE_REASON_REPLACED)), std::string("replaced"));
    EXPECT_EQ(std::string(closeReasonName(CLOSE_REASON_UNPAIRED)), std::string("unpaired"));
}

static void test_capabilityBits() {
    TEST("capability bits: distinct powers of two; the audio accessors read their own bit");
    // A reused or overlapping bit would silently grant a stream the sender
    // never advertised, so pin the whole word, not just the new entries.
    const uint16_t all[] = {CAP_ANALOG_TRIGGERS, CAP_RUMBLE,      CAP_MOTION, CAP_LIGHTBAR,
                            CAP_TRIGGER_EFFECTS, CAP_PLAYER_LEDS, CAP_MIC,    CAP_SPEAKER};
    uint16_t seen = 0;
    for (uint16_t bit : all) {
        EXPECT((bit & (uint16_t)(bit - 1)) == 0); // exactly one bit set
        EXPECT((seen & bit) == 0);                // never reused
        seen |= bit;
    }
    EXPECT_EQ((int)CAP_MIC, 0x0040);
    EXPECT_EQ((int)CAP_SPEAKER, 0x0080);

    Controller c;
    c.caps = CAP_MIC;
    EXPECT(c.micCapable());
    EXPECT(!c.speakerCapable());
    c.caps = CAP_SPEAKER;
    EXPECT(!c.micCapable());
    EXPECT(c.speakerCapable());
    c.caps = CAP_MIC | CAP_SPEAKER;
    EXPECT(c.micCapable());
    EXPECT(c.speakerCapable());
    // Neighbouring caps must not bleed into the audio accessors.
    c.caps = bits::low16(bits::u32(CAP_LIGHTBAR) | CAP_TRIGGER_EFFECTS | CAP_PLAYER_LEDS);
    EXPECT(!c.micCapable());
    EXPECT(!c.speakerCapable());

    // The mic-mute button is the one free bit in the XINPUT-shaped word; it
    // must not collide with Guide (0x0400), which the identity encoders map.
    // A compile-time invariant, so it fails the build rather than a test run.
    static_assert((WBUTTON_MIC_MUTE & 0x0400U) == 0,
                  "WBUTTON_MIC_MUTE must not collide with the XUSB Guide bit");
    EXPECT_EQ((int)WBUTTON_MIC_MUTE, 0x0800);
    GamepadReport g;
    g.wButtons = WBUTTON_MIC_MUTE;
    EXPECT_EQ((int)g.wButtons, 0x0800);
}

static void test_wireConstants() {
    TEST("wire constants: remaining opcodes + close reasons + protocol version");
    EXPECT_EQ((int)MSG_GAMEPAD_DATA, 0x0001);
    EXPECT_EQ((int)MSG_HEARTBEAT_PING, 0x0002);
    EXPECT_EQ((int)MSG_HEARTBEAT_ACK, 0x0003);
    EXPECT_EQ((int)MSG_RUMBLE, 0x0009);
    EXPECT_EQ((int)MSG_MOTION, 0x000A);
    EXPECT_EQ((int)MSG_BATTERY, 0x000B);
    EXPECT_EQ((int)MSG_TOUCHPAD, 0x000C);
    EXPECT_EQ((int)MSG_LIGHTBAR, 0x000D);
    EXPECT_EQ((int)MSG_SESSION_CLOSE, 0x000F);
    EXPECT_EQ((int)MSG_TRIGGER_EFFECTS, 0x0010);
    EXPECT_EQ((int)MSG_PLAYER_LEDS, 0x0011);
    EXPECT_EQ((int)MSG_MIC_AUDIO, 0x0012);
    EXPECT_EQ((int)MSG_SPEAKER_AUDIO, 0x0013);
    EXPECT_EQ((int)MSG_MIC_LED, 0x0014);
    EXPECT_EQ((int)MSG_HAPTIC_AUDIO, 0x0015);
    EXPECT_EQ((int)MSG_POINTER, 0x0016);
    EXPECT_EQ((int)MSG_POINTER_REFUSED, 0x0017);
    EXPECT_EQ(POINTER_REFUSED_WIRE_PAYLOAD_BYTES, 1);
    EXPECT_EQ((int)POINTER_REFUSED_CLEARED, 0);
    EXPECT_EQ((int)POINTER_REFUSED_ACTIVE, 1);
    EXPECT_EQ(std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST), std::string("disabledByHost"));
    EXPECT_EQ((int)CAP_HAPTIC_AUDIO, 0x0100);
    EXPECT_EQ((int)CAP_EXTENDED_BUTTONS, 0x0200);
    // Protocol 5 added session-scoped MSG_POINTER (0x0016), MSG_POINTER_REFUSED
    // (0x0017), and allowMouseControl ("disabledByHost"). Protocol 6 added the
    // screen grant, the 4-byte heartbeat and MSG_SCREEN_STATE (0x0018); floor stays at 1.
    EXPECT_EQ((int)MSG_SCREEN_STATE, 0x0018);
    EXPECT_EQ(SCREEN_STATE_WIRE_PAYLOAD_BYTES, 4);
    EXPECT_EQ(HEARTBEAT_SCREEN_EPOCH_BYTES, 4);
    EXPECT_EQ(DEFAULT_SCREEN_PORT, 9880);
    EXPECT_EQ(PROTOCOL_VERSION_SCREEN, 6);
    EXPECT_EQ(PROTOCOL_VERSION, 7);
    EXPECT_EQ(PROTOCOL_VERSION_MIN, 1);
    EXPECT_EQ(SESSION_SALT_SIZE, 8);
    EXPECT_EQ(SESSION_SALT_SIZE_V7, 32);
    EXPECT_EQ((int)MSG_KEYBOARD, 0x0019);
    EXPECT_EQ((int)MSG_TEXT, 0x001A);
    EXPECT_EQ((int)MSG_POINTER_ABS, 0x001B);
    EXPECT_EQ((int)MSG_POINTER_REL, 0x001C);
    EXPECT_EQ((int)MSG_TOUCH, 0x001D);
    EXPECT_EQ((int)MSG_PEN, 0x001E);
    EXPECT_EQ((int)MSG_CLIPBOARD, 0x001F);
    EXPECT_EQ((int)MSG_SESSION_MODE, 0x0020);
    EXPECT_EQ((int)CRYPTO_DIR_CLIENT_TO_SERVER, 0);
    EXPECT_EQ((int)CRYPTO_DIR_SERVER_TO_CLIENT, 1);
}

// The screen host the tests stand in for: the two functions are plain pointers
// read under the state lock, so what they answer lives in statics.
struct FakeScreen : IScreenNoticePort {
    static inline HostMediaSupport support{};
    static inline bool allowed = false;
    satellite::screen::ScreenEpoch epoch{41};
    std::vector<std::pair<uint32_t, uint32_t>> notices;

    FakeScreen() {
        support = {true, true, true, true};
        allowed = true;
    }
    void sendScreenState(const SessionEndpoint& to, uint32_t value) override {
        notices.emplace_back(to.token, value);
    }
    static HostMediaSupport readSupport() { return support; }
    static bool readAllowed() { return allowed; }
    SessionService::ScreenHost host() { return {readSupport, readAllowed, &epoch, this}; }
};

static SessionUpsertResult upsertScreen(SessionService& svc, const std::string& id,
                                        int protocolVersion = PROTOCOL_VERSION,
                                        bool requestScreen = true) {
    return svc.upsertSession(id, "Phone", "192.168.1.9", TEST_KEY, {}, false, protocolVersion,
                             requestScreen);
}

static void test_screenGrant_reasonsInOrder() {
    TEST("screen grant: granted when supported, allowed and available");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    FakeScreen screen;
    svc.setScreenHost(screen.host());
    const auto granted = upsertScreen(svc, "a");
    EXPECT(granted.screenRequested && granted.screen.granted);
    EXPECT_EQ(std::string(granted.screen.denyReason), std::string());

    TEST("screen grant: not built beats switched off, switched off beats an encoder that is down");
    FakeScreen::support.screenAvailable = false;
    EXPECT_EQ(std::string(upsertScreen(svc, "a").screen.denyReason),
              std::string(HOST_FEATURE_DENY_BACKEND_UNAVAILABLE));
    FakeScreen::allowed = false;
    EXPECT_EQ(std::string(upsertScreen(svc, "a").screen.denyReason),
              std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST));
    FakeScreen::support = {};
    EXPECT_EQ(std::string(upsertScreen(svc, "a").screen.denyReason),
              std::string(HOST_FEATURE_DENY_NOT_SUPPORTED));

    TEST("screen grant: a service with no screen host answers notSupported");
    SessionService bare(vigem, client, log);
    EXPECT_EQ(std::string(upsertScreen(bare, "a").screen.denyReason),
              std::string(HOST_FEATURE_DENY_NOT_SUPPORTED));
}

static void test_screenGrant_onlyWhenAskedAtProtocol6() {
    TEST("screen grant: a session settled below protocol 6 never asks and never holds it");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    FakeScreen screen;
    svc.setScreenHost(screen.host());
    for (int version = PROTOCOL_VERSION_MIN; version < PROTOCOL_VERSION_SCREEN; version++) {
        const auto r = upsertScreen(svc, "old", version);
        EXPECT(!r.screenRequested && !r.screen.granted);
        svc.handleHeartbeat(r.token, 0);
        svc.notifyScreenEpochMoved();
        const uint16_t epoch = svc.getSessionView(r.connectionId, "old").epoch;
        FakeScreen::allowed = !FakeScreen::allowed;
        svc.notifyScreenPolicyChanged();
        EXPECT_EQ(svc.getSessionView(r.connectionId, "old").epoch, epoch);
        FakeScreen::allowed = true;
        svc.notifyScreenPolicyChanged();
    }
    EXPECT(screen.notices.empty());

    TEST("screen grant: a protocol 6 session that did not ask holds nothing");
    const auto quiet = upsertScreen(svc, "quiet", PROTOCOL_VERSION, false);
    EXPECT(!quiet.screenRequested && !quiet.screen.granted);

    TEST("screen grant: asked per PUT, so one without the request gives it back");
    EXPECT(upsertScreen(svc, "quiet").screen.granted);
    EXPECT(!upsertScreen(svc, "quiet", PROTOCOL_VERSION, false).screen.granted);
}

static void test_screenPolicy_movesTheSessionEpochBothWays() {
    TEST("allowScreen off: each session that asked moves its epoch once and reads disabledByHost");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    FakeScreen screen;
    svc.setScreenHost(screen.host());
    const auto asked = upsertScreen(svc, "asked");
    const auto silent = upsertScreen(svc, "silent", PROTOCOL_VERSION, false);
    const uint16_t before = svc.getSessionView(asked.connectionId, "asked").epoch;
    const uint16_t silentBefore = svc.getSessionView(silent.connectionId, "silent").epoch;

    FakeScreen::allowed = false;
    svc.notifyScreenPolicyChanged();
    auto view = svc.getSessionView(asked.connectionId, "asked");
    EXPECT_EQ(view.epoch, static_cast<uint16_t>(before + 1));
    EXPECT(view.screenRequested && !view.screen.granted);
    EXPECT_EQ(std::string(view.screen.denyReason), std::string(HOST_FEATURE_DENY_DISABLED_BY_HOST));
    svc.handleHeartbeat(asked.token);
    EXPECT_EQ(client.lastAckEpoch, view.epoch);
    svc.notifyScreenPolicyChanged();
    EXPECT_EQ(svc.getSessionView(asked.connectionId, "asked").epoch, view.epoch);

    TEST("allowScreen on again: the epoch moves once more and the grant is back");
    FakeScreen::allowed = true;
    svc.notifyScreenPolicyChanged();
    view = svc.getSessionView(asked.connectionId, "asked");
    EXPECT_EQ(view.epoch, static_cast<uint16_t>(before + 2));
    EXPECT(view.screen.granted);
    EXPECT_EQ(svc.getSessionView(silent.connectionId, "silent").epoch, silentBefore);

    TEST("an encoder that goes away moves the epoch too, with its own reason");
    FakeScreen::support.screenAvailable = false;
    svc.notifyScreenPolicyChanged();
    view = svc.getSessionView(asked.connectionId, "asked");
    EXPECT_EQ(view.epoch, static_cast<uint16_t>(before + 3));
    EXPECT_EQ(std::string(view.screen.denyReason),
              std::string(HOST_FEATURE_DENY_BACKEND_UNAVAILABLE));

    TEST("a host that cannot show its screen still moves the epoch with the switch");
    FakeScreen::support = {};
    svc.notifyScreenPolicyChanged();
    const uint16_t inert = svc.getSessionView(asked.connectionId, "asked").epoch;
    FakeScreen::allowed = false;
    svc.notifyScreenPolicyChanged();
    view = svc.getSessionView(asked.connectionId, "asked");
    EXPECT_EQ(view.epoch, static_cast<uint16_t>(inert + 1));
    EXPECT_EQ(std::string(view.screen.denyReason), std::string(HOST_FEATURE_DENY_NOT_SUPPORTED));
}

static void test_screenEpoch_heartbeatAnswersOnlyAnotherEpoch() {
    TEST("screen epoch: a heartbeat at another epoch gets the ACK and then SCREEN_STATE");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    FakeScreen screen;
    svc.setScreenHost(screen.host());
    const auto r = upsertScreen(svc, "viewer");
    svc.handleHeartbeat(r.token, 0);
    EXPECT_EQ(client.heartbeatAckCalls, 1);
    EXPECT_EQ(screen.notices.size(), size_t{1});
    if (!screen.notices.empty()) {
        EXPECT_EQ(screen.notices[0].first, r.token);
        EXPECT_EQ(screen.notices[0].second, 41u);
    }

    TEST("screen epoch: the same epoch, or a heartbeat that names none, gets the ACK alone");
    svc.handleHeartbeat(r.token, 41);
    svc.handleHeartbeat(r.token);
    EXPECT_EQ(client.heartbeatAckCalls, 3);
    EXPECT_EQ(screen.notices.size(), size_t{1});

    TEST("screen epoch: a session that lost the grant is not told");
    FakeScreen::allowed = false;
    svc.notifyScreenPolicyChanged();
    svc.handleHeartbeat(r.token, 0);
    EXPECT_EQ(screen.notices.size(), size_t{1});
}

static void test_screenEpoch_moveReachesEveryHolder() {
    TEST("screen epoch: a move is sent to each session that holds the grant, and to no other");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    FakeScreen screen;
    svc.setScreenHost(screen.host());
    const auto a = upsertScreen(svc, "a");
    const auto b = upsertScreen(svc, "b");
    upsertScreen(svc, "c", PROTOCOL_VERSION, false);
    EXPECT_EQ(screen.epoch.move(), 42u);
    svc.notifyScreenEpochMoved();
    EXPECT_EQ(screen.notices.size(), size_t{2});
    std::vector<uint32_t> told;
    for (const auto& [token, value] : screen.notices) {
        EXPECT_EQ(value, 42u);
        told.push_back(token);
    }
    EXPECT(std::find(told.begin(), told.end(), a.token) != told.end());
    EXPECT(std::find(told.begin(), told.end(), b.token) != told.end());

    TEST("screen epoch: never 0, at the start or over the top");
    EXPECT_EQ(satellite::screen::ScreenEpoch(0).current(), 1u);
    satellite::screen::ScreenEpoch top(UINT32_MAX);
    EXPECT_EQ(top.move(), 1u);
    EXPECT_EQ(top.current(), 1u);
}

// What a session's end tells the screen, and whether the service held a lock then.
struct ScreenSessionsProbe : IScreenSessionsPort {
    SessionService* svc = nullptr;
    std::vector<std::pair<std::string, SessionEnding>> ended;
    std::vector<std::string> ungranted;
    int policyChanges = 0;

    std::vector<uint64_t> grants;

    void onSessionsEnded(const std::vector<EndedSession>& sessions, SessionEnding how) override {
        for (const EndedSession& session : sessions) {
            ended.emplace_back(session.deviceId, how);
            grants.push_back(session.grant);
        }
        // Would never return under the state lock.
        EXPECT(!svc->holdsScreenGrant(sessions.front().deviceId));
    }
    void onScreenGrantLost(const EndedSession& session) override {
        ungranted.push_back(session.deviceId);
        grants.push_back(session.grant);
    }
    void onScreenPolicyChanged() override {
        policyChanges++;
        svc->notifyScreenEpochMoved();
    }
    bool lastWas(const std::string& id, SessionEnding how) const {
        return !ended.empty() && ended.back() == std::pair{id, how};
    }
};

static void test_screenSessions_everyEndIsTold() {
    TEST("screen sessions: each way a session ends is told once, by device, outside the locks");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    FakeScreen screen;
    ScreenSessionsProbe probe;
    probe.svc = &svc;
    SessionService::ScreenHost host = screen.host();
    host.sessions = &probe;
    svc.setScreenHost(host);

    const auto a = upsertScreen(svc, "a");
    EXPECT(svc.holdsScreenGrant("a") && !svc.holdsScreenGrant("b"));
    const uint64_t first = svc.screenGrantOf("a");
    svc.closeSessionById(a.connectionId, "a", CLOSE_REASON_REPLACED, false);
    EXPECT(probe.lastWas("a", SessionEnding::Closed));
    EXPECT_EQ(svc.closeSessionById(a.connectionId, "a", CLOSE_REASON_KICKED, true), -1);
    EXPECT_EQ(probe.ended.size(), size_t{1});

    upsertScreen(svc, "b");
    svc.closeSessionsForDevice("b", CLOSE_REASON_UNPAIRED);
    EXPECT(probe.lastWas("b", SessionEnding::Unpaired));

    const auto c = upsertScreen(svc, "c");
    svc.backdateForTest(c.token, 1000, 1000);
    EXPECT_EQ(svc.reapTimedOut(), 1);
    EXPECT_EQ(probe.ended.size(), size_t{3});
    EXPECT(probe.lastWas("c", SessionEnding::TimedOut));

    upsertScreen(svc, "d");
    upsertScreen(svc, "e");
    svc.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    EXPECT_EQ(probe.ended.size(), size_t{5});
    EXPECT(probe.ended.back().second == SessionEnding::Shutdown);
    upsertScreen(svc, "k");
    svc.closeSessionsForDevice("k", CLOSE_REASON_KICKED);
    EXPECT(probe.lastWas("k", SessionEnding::Kicked));
    svc.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    svc.closeSessionsForDevice("d", CLOSE_REASON_KICKED);
    EXPECT_EQ(probe.ended.size(), size_t{6});

    TEST("an unpair with no session is told all the same: the device's record goes with it");
    svc.closeSessionsForDevice("d", CLOSE_REASON_UNPAIRED);
    EXPECT(probe.lastWas("d", SessionEnding::Unpaired));

    TEST("screen sessions: a PUT that leaves the session without the grant is told");
    upsertScreen(svc, "f");
    EXPECT(probe.ungranted.empty());
    upsertScreen(svc, "f", PROTOCOL_VERSION, false);
    EXPECT(probe.ungranted == std::vector<std::string>{"f"});

    TEST("screen sessions: a session's end names no grant made after it");
    const uint64_t lost = probe.grants.back();
    upsertScreen(svc, "f");
    EXPECT(svc.screenGrantOf("f") > lost && lost >= first);
    const uint64_t held = svc.screenGrantOf("f");
    upsertScreen(svc, "f");
    EXPECT_EQ(svc.screenGrantOf("f"), held);

    TEST("screen sessions: the switch and the encoder are told once for each change");
    const int before = probe.policyChanges;
    svc.notifyScreenPolicyChanged();
    EXPECT_EQ(probe.policyChanges, before);
    FakeScreen::allowed = false;
    svc.notifyScreenPolicyChanged();
    svc.notifyScreenPolicyChanged();
    EXPECT_EQ(probe.policyChanges, before + 1);
    FakeScreen::allowed = true;
    FakeScreen::support.screenAvailable = false;
    svc.notifyScreenPolicyChanged();
    EXPECT_EQ(probe.policyChanges, before + 2);
    FakeScreen::support.screenAvailable = true;
    svc.notifyScreenPolicyChanged();
    EXPECT_EQ(probe.policyChanges, before + 3);
}

static void test_touchpad_refusedInjectionCountedAndLoggedOncePerRun() {
    TEST("touchpad: a host that refuses pointer injection is counted and logged once per run");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1",
                    "Pixel", /*mouseControl=*/true);
    vigem.submitRelativeMouseReturnVal = false;
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000));
    EXPECT_EQ(svc.pointerCounts().refused, (uint64_t)0);
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)0);
    EXPECT(!routeTouch(svc, r.token, 0, mkTouch(true, 1, 500, 500, 1016)));
    EXPECT(!routeTouch(svc, r.token, 0, mkTouch(true, 1, 1000, 1000, 1032)));
    EXPECT(!routeTouch(svc, r.token, 0, mkTouch(true, 1, 1500, 1500, 1048)));
    EXPECT_EQ(svc.pointerCounts().refused, (uint64_t)3);
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)0);
    EXPECT_EQ(log.countContaining("refused to inject pointer input for Pixel"), 1);
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 4);

    TEST("touchpad: the first accepted frame after a refusal run logs the recovery and its length");
    vigem.submitRelativeMouseReturnVal = true;
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 1, 2000, 2000, 1064)));
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)1);
    EXPECT_EQ(log.countContaining("accepting pointer input for Pixel again after 3 refused frames"),
              1);

    TEST("touchpad: a new refusal run inside the log interval is counted but not logged again");
    vigem.submitRelativeMouseReturnVal = false;
    EXPECT(!routeTouch(svc, r.token, 0, mkTouch(true, 1, 2500, 2500, 1080)));
    EXPECT_EQ(svc.pointerCounts().refused, (uint64_t)4);
    EXPECT_EQ(log.countContaining("refused to inject pointer input"), 1);
    vigem.submitRelativeMouseReturnVal = true;
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 1, 3000, 3000, 1096)));
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)2);
    EXPECT_EQ(log.countContaining("accepting pointer input"), 1);

    TEST("touchpad: once the log interval has lapsed the next refusal run is logged");
    svc.backdatePointerRefusalLogForTest(r.token, POINTER_REFUSAL_LOG_INTERVAL_SEC + 1);
    vigem.submitRelativeMouseReturnVal = false;
    EXPECT(!routeTouch(svc, r.token, 0, mkTouch(true, 1, 3500, 3500, 1112)));
    EXPECT_EQ(log.countContaining("refused to inject pointer input"), 2);
}

static void test_touchpad_idleFramesDoNotTouchTheRefusalRun() {
    TEST("touchpad: idle frames neither count as injections nor end a refusal run");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1",
                    "Pixel", /*mouseControl=*/true);
    vigem.submitRelativeMouseReturnVal = false;
    routeTouch(svc, r.token, 0, mkTouch(true, 1, 0, 0, 1000));
    EXPECT(!routeTouch(svc, r.token, 0, mkTouch(true, 1, 500, 500, 1016)));
    EXPECT_EQ(log.countContaining("refused to inject pointer input"), 1);
    vigem.submitRelativeMouseReturnVal = true;
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 1, 500, 500, 1032)));
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)0);
    EXPECT_EQ(svc.pointerCounts().refused, (uint64_t)1);
    EXPECT_EQ(log.countContaining("accepting pointer input"), 0);
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 1, 1000, 1000, 1048)));
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)1);
    EXPECT_EQ(log.countContaining("accepting pointer input for Pixel again after 1 refused frame"),
              1);

    TEST("touchpad: a button edge with no motion is an injection attempt");
    EXPECT(routeTouch(svc, r.token, 0, mkTouch(true, 1, 1000, 1000, 1064, /*button=*/true)));
    EXPECT_EQ(svc.pointerCounts().injected, (uint64_t)2);
}

static void test_reap_logsASilentLinkOnceBeforeReaping() {
    TEST("reap: a link that has gone silent is logged once with its silence and the time left");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    auto r = upsert(svc, {makeDesc(0)}, "dev1", "Pixel");
    const int stalledSec = HEARTBEAT_INTERVAL_SEC * HEARTBEAT_STALL_FACTOR + 1;
    const int reapSec = HEARTBEAT_INTERVAL_SEC * HEARTBEAT_MISS_MAX;
    svc.backdateForTest(r.token, stalledSec, 1);
    EXPECT_EQ(svc.reapTimedOut(), 0);
    EXPECT_EQ(log.countContaining("Link to Pixel (" + r.connectionId + ") has gone silent"), 1);
    EXPECT(log.contains("no packet for " + std::to_string(stalledSec) + " s (reaper in " +
                        std::to_string(reapSec - stalledSec) + " s)"));
    EXPECT_EQ(svc.reapTimedOut(), 0);
    EXPECT_EQ(log.countContaining("has gone silent"), 1);

    TEST("reap: a packet clears the silence so a later stall is logged again");
    svc.updatePostDecryptV4(r.token, 1, 0x0100007f, 5555);
    EXPECT_EQ(svc.reapTimedOut(), 0);
    svc.backdateForTest(r.token, stalledSec, 1);
    EXPECT_EQ(svc.reapTimedOut(), 0);
    EXPECT_EQ(log.countContaining("has gone silent"), 2);

    TEST("reap: the reaper line carries the silence duration");
    svc.backdateForTest(r.token, 60, 1);
    EXPECT_EQ(svc.reapTimedOut(), 1);
    EXPECT(log.contains("Reaper: timed out connection for Pixel (" + r.connectionId +
                        ") after 60 s without a packet"));
}

static void test_reap_inGraceSilenceIsNotLogged() {
    TEST("reap: a stale-but-in-grace session is not reported as silent");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    auto r = upsert(svc, {makeDesc(0)}, "dev1", "Pixel");
    svc.backdateForTest(r.token, 60, -60);
    EXPECT_EQ(svc.reapTimedOut(), 0);
    EXPECT_EQ(log.countContaining("has gone silent"), 0);
}

struct PointerSessionFixture {
    MockViGem backend_;
    MockClient client_;
    MockLog log_;
    SessionService svc_{backend_, client_, log_};
    SessionUpsertResult session_ = upsert(
        svc_, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "pointer", "D", true);

    void holdButtons() {
        TouchpadReport report = mkTouch(true, 1, 0, 0, 1000, true);
        report.rightPressed = true;
        report.middlePressed = true;
        EXPECT(routeTouch(svc_, session_.token, 0, report));
    }

    void settle() { svc_.drainPointerForTest(); }

    void expectReleased() {
        settle();
        EXPECT(!backend_.lastMouseButton);
        EXPECT(!backend_.lastMouseRight);
        EXPECT(!backend_.lastMouseMiddle);
    }
};

static void test_pointer_closeReleasesButtons() {
    TEST("pointer: closing a session releases all injected buttons");
    PointerSessionFixture f;
    f.holdButtons();
    EXPECT_EQ(
        f.svc_.closeSessionById(f.session_.connectionId, "pointer", CLOSE_REASON_KICKED, true), 1);
    f.expectReleased();
}

static void test_pointer_timeoutReleasesButtons() {
    TEST("pointer: timing out a session releases all injected buttons");
    PointerSessionFixture f;
    f.holdButtons();
    f.svc_.backdateForTest(f.session_.token, 30, 30);
    EXPECT_EQ(f.svc_.reapTimedOut(), 1);
    f.expectReleased();
}

static void test_pointer_shutdownReleasesButtons() {
    TEST("pointer: shutdown releases all injected buttons");
    PointerSessionFixture f;
    f.holdButtons();
    f.svc_.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    f.expectReleased();
}

static void test_pointer_removeReleasesButtons() {
    TEST("pointer: removing a controller releases its buttons");
    PointerSessionFixture f;
    f.holdButtons();
    uint16_t epoch = 0;
    EXPECT(f.svc_.removeController(f.session_.connectionId, "pointer", 0, epoch));
    f.expectReleased();
}

static void test_pointer_modesReleaseButtons() {
    for (const uint8_t mode : {TOUCHPAD_MODE_OFF, TOUCHPAD_MODE_DS4}) {
        TEST("pointer: leaving mouse mode releases its buttons");
        PointerSessionFixture f;
        f.holdButtons();
        ControllerApplyResult applied;
        uint16_t epoch = 0;
        const ControllerDescriptor desc = makeDesc(0, CONTROLLER_TYPE_XBOX, 0, mode);
        EXPECT(f.svc_.applyController(f.session_.connectionId, "pointer", desc, applied, epoch));
        f.expectReleased();
    }
}

static void test_pointer_grantRevocationReleasesButtons() {
    TEST("pointer: revoking the session grant releases its buttons");
    PointerSessionFixture f;
    f.holdButtons();
    const auto changed = upsert(f.svc_, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)},
                                "pointer", "D", false);
    EXPECT(!changed.mouseControlGranted);
    f.expectReleased();
}

static void test_pointer_rotationReanchorsGesture() {
    TEST("pointer: a replacement transport cannot continue the old gesture");
    PointerSessionFixture f;
    f.holdButtons();
    const auto replacement = upsert(
        f.svc_, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "pointer", "D", true);
    f.expectReleased();
    EXPECT(routeTouch(f.svc_, replacement.token, 0, mkTouch(true, 1, 30000, 30000, 1004)));
    EXPECT_EQ(f.backend_.lastMouseDx, 0);
    EXPECT_EQ(f.backend_.lastMouseDy, 0);
}

static void test_pointer_omittedSlotReleasesButtons() {
    TEST("pointer: an omitted controller releases its old buttons");
    PointerSessionFixture f;
    f.holdButtons();
    const auto replacement = upsert(f.svc_, {}, "pointer", "D", true);
    EXPECT(replacement.controllers.empty());
    f.expectReleased();
}

static void test_pointer_rejectedReplugPreservesOwnership() {
    TEST("pointer: a rejected replacement leaves the existing controller's buttons held");
    PointerSessionFixture f;
    f.holdButtons();
    f.backend_.pluginReturnVal = false;
    ControllerApplyResult applied;
    uint16_t epoch = 0;
    const ControllerDescriptor desc =
        makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, 0, TOUCHPAD_MODE_MOUSE);
    EXPECT(f.svc_.applyController(f.session_.connectionId, "pointer", desc, applied, epoch));
    EXPECT_EQ(applied.result, APPLY_ERR_REPLUG_FAIL);
    f.settle();
    EXPECT(f.backend_.lastMouseButton);
    EXPECT(f.backend_.lastMouseRight);
    EXPECT(f.backend_.lastMouseMiddle);
}

static void test_pointer_sharedOwnershipSurvivesRelease() {
    TEST("pointer: another session's release does not release a held button");
    PointerSessionFixture f;
    f.holdButtons();
    const auto other = upsert(f.svc_, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)},
                              "other", "Other", true);
    EXPECT(routeTouch(f.svc_, other.token, 0, mkTouch(true, 1, 0, 0, 1000, true)));
    EXPECT(f.backend_.lastMouseRight);
    EXPECT(f.backend_.lastMouseMiddle);
    EXPECT_EQ(
        f.svc_.closeSessionById(f.session_.connectionId, "pointer", CLOSE_REASON_KICKED, true), 1);
    f.settle();
    EXPECT(f.backend_.lastMouseButton);
    EXPECT(!f.backend_.lastMouseRight);
    EXPECT(!f.backend_.lastMouseMiddle);
    EXPECT(routeTouch(f.svc_, other.token, 0, mkTouch(false, 1, 0, 0, 1004)));
    f.expectReleased();
}

static void test_pointer_twoSlotsOwnButtonsIndependently() {
    TEST("pointer: each controller owns its own button contribution");
    PointerSessionFixture f;
    ControllerApplyResult applied;
    uint16_t epoch = 0;
    const ControllerDescriptor desc = makeDesc(1, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE);
    EXPECT(f.svc_.applyController(f.session_.connectionId, "pointer", desc, applied, epoch));
    f.holdButtons();
    EXPECT(routeTouch(f.svc_, f.session_.token, 1, mkTouch(true, 1, 0, 0, 1000, true)));
    EXPECT(f.svc_.removeController(f.session_.connectionId, "pointer", 0, epoch));
    f.settle();
    EXPECT(f.backend_.lastMouseButton);
    EXPECT(!f.backend_.lastMouseRight);
    EXPECT(!f.backend_.lastMouseMiddle);
    EXPECT(f.svc_.removeController(f.session_.connectionId, "pointer", 1, epoch));
    f.expectReleased();
}

static void test_pointer_replugReleasesButtons() {
    TEST("pointer: replacing a controller releases its old button contribution");
    PointerSessionFixture f;
    f.holdButtons();
    ControllerApplyResult applied;
    uint16_t epoch = 0;
    const ControllerDescriptor desc =
        makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, 0, TOUCHPAD_MODE_MOUSE);
    EXPECT(f.svc_.applyController(f.session_.connectionId, "pointer", desc, applied, epoch));
    EXPECT_EQ(applied.result, APPLY_OK);
    f.expectReleased();
}

static void test_pointer_failedReleaseRetriesDuringMaintenance() {
    TEST("pointer: a refused lifecycle release retries after the session is gone");
    PointerSessionFixture f;
    f.holdButtons();
    f.backend_.submitRelativeMouseReturnVal = false;
    EXPECT_EQ(
        f.svc_.closeSessionById(f.session_.connectionId, "pointer", CLOSE_REASON_KICKED, true), 1);
    f.settle();
    const int beforeRetry = f.backend_.submitRelativeMouseCalls;
    f.backend_.submitRelativeMouseReturnVal = true;
    f.svc_.refreshIdleInput();
    f.settle();
    EXPECT_EQ(f.backend_.submitRelativeMouseCalls, beforeRetry + 1);
    f.expectReleased();
    f.svc_.refreshIdleInput();
    f.settle();
    EXPECT_EQ(f.backend_.submitRelativeMouseCalls, beforeRetry + 1);
}

static void test_maintenance_driverRecheckReachesTheBackend() {
    TEST("maintenance: the driver recheck reaches the backend once per tick, with no session");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    svc.recheckDrivers();
    EXPECT_EQ(vigem.recheckDriversCalls, 1);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX)}, "dev1", "D", true);
    svc.recheckDrivers();
    EXPECT_EQ(vigem.recheckDriversCalls, 2);
}

static void test_pointer_framesInjectInOrderOnThePointerThread() {
    TEST("pointer: mouse frames reach the host in the order they arrived");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    const int frames = 60;
    for (int i = 0; i < frames; i++) {
        TouchpadReport tr =
            mkTouch(true, 1, static_cast<int16_t>(i * 50), 0,
                    1000 + static_cast<uint32_t>(i) * TOUCHPAD_MOUSE_REFERENCE_MS, i % 3 == 0);
        tr.rightPressed = i % 2 == 0;
        EXPECT(svc.handleTouchpadData(r.token, 0, tr));
    }
    EXPECT(svc.drainPointerForTest());
    EXPECT_EQ(vigem.submitRelativeMouseCalls, frames);
    EXPECT_EQ((int)vigem.mouseButtonLog.size(), frames);
    int outOfOrder = 0;
    for (size_t i = 0; i < vigem.mouseButtonLog.size(); i++) {
        const MouseButtons& seen = vigem.mouseButtonLog[i];
        if (seen.left != (i % 3 == 0) || seen.right != (i % 2 == 0)) outOfOrder++;
    }
    EXPECT_EQ(outOfOrder, 0);

    TEST("pointer: the injections run on the pointer thread, not the receive thread");
    const std::thread::id pointer = svc.pointerThreadForTest();
    EXPECT(pointer != std::thread::id{});
    EXPECT(pointer != std::this_thread::get_id());
    int foreign = 0;
    for (const std::thread::id caller : vigem.mouseCallers) {
        if (caller != pointer) foreign++;
    }
    EXPECT_EQ(foreign, 0);
}

static void test_pointer_refusedFrameRetriesDuringMaintenance() {
    TEST("pointer: a refused frame leaves a retry for the maintenance tick");
    PointerSessionFixture f;
    f.backend_.submitRelativeMouseReturnVal = false;
    EXPECT(!routeTouch(f.svc_, f.session_.token, 0, mkTouch(true, 1, 0, 0, 1000, true)));
    const int beforeRetry = f.backend_.submitRelativeMouseCalls;
    f.backend_.submitRelativeMouseReturnVal = true;
    f.svc_.refreshIdleInput();
    f.settle();
    EXPECT_EQ(f.backend_.submitRelativeMouseCalls, beforeRetry + 1);
    EXPECT(f.backend_.lastMouseButton);
    EXPECT_EQ(f.backend_.lastMouseDx, 0);
    EXPECT_EQ(f.backend_.lastMouseDy, 0);
    f.svc_.refreshIdleInput();
    f.settle();
    EXPECT_EQ(f.backend_.submitRelativeMouseCalls, beforeRetry + 1);
}

static void test_pointer_nothingButThePointerThreadInjects() {
    TEST("pointer: frames, releases and retries all inject from the pointer thread alone");
    PointerSessionFixture f;
    ControllerApplyResult applied;
    uint16_t epoch = 0;
    EXPECT(f.svc_.applyController(f.session_.connectionId, "pointer",
                                  makeDesc(1, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE),
                                  applied, epoch));
    f.holdButtons();
    EXPECT(routeTouch(f.svc_, f.session_.token, 1, mkTouch(true, 1, 0, 0, 1000, true)));
    EXPECT(f.svc_.applyController(f.session_.connectionId, "pointer",
                                  makeDesc(1, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_OFF), applied,
                                  epoch));
    f.backend_.submitRelativeMouseReturnVal = false;
    EXPECT(f.svc_.removeController(f.session_.connectionId, "pointer", 0, epoch));
    f.settle();
    f.backend_.submitRelativeMouseReturnVal = true;
    f.svc_.refreshIdleInput();
    f.expectReleased();
    const auto other = upsert(f.svc_, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)},
                              "pointer", "D", true);
    EXPECT(routeTouch(f.svc_, other.token, 0, mkTouch(true, 1, 0, 0, 1000, true)));
    EXPECT_EQ(f.svc_.closeSessionById(other.connectionId, "pointer", CLOSE_REASON_KICKED, true), 1);
    f.svc_.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    f.expectReleased();
    const std::thread::id pointer = f.svc_.pointerThreadForTest();
    EXPECT(pointer != std::thread::id{});
    EXPECT(f.backend_.mouseCallers.size() >= 6);
    int foreign = 0;
    for (const std::thread::id caller : f.backend_.mouseCallers) {
        if (caller != pointer) foreign++;
    }
    EXPECT_EQ(foreign, 0);
}

static void test_receivePath_mouseFramesNeverWaitForTheServiceLock() {
    TEST(
        "receive path: a mouse-mode touchpad frame is routed without waiting for the service lock");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);

    auto r =
        upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, 0, TOUCHPAD_MODE_MOUSE)}, "dev1", "D", true);
    bool routed = false;
    EXPECT(finishesWhileServiceLockHeld(svc, client, [&] {
        routed = svc.handleTouchpadData(r.token, 0, mkTouch(true, 1, 0, 0, 1000, true));
    }));
    EXPECT(routed);
    EXPECT(svc.drainPointerForTest());
    EXPECT_EQ(vigem.submitRelativeMouseCalls, 1);
    EXPECT(vigem.lastMouseButton);
}

struct ContendedRumbleFixture {
    MockViGem backend_;
    MockClient client_;
    MockLog log_;
    SessionService svc_{backend_, client_, log_};
    SessionUpsertResult session_ =
        upsert(svc_, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE)});
    uint32_t serial_ = backend_.pluggedSerials.back();
    SessionUpsertResult other_ = upsert(svc_, {}, "other", "Other");
    RumbleReport latest_{};
    uint16_t durationMs_ = RUMBLE_WIRE_DURATION_MS;

    void publish() { svc_.handleRumbleFromBackend(serial_, latest_, durationMs_); }
    void contend() {
        std::thread worker;
        client_.onSessionClose = [&] {
            worker = std::thread(&ContendedRumbleFixture::publish, this);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        };
        EXPECT_EQ(svc_.closeSessionById(other_.connectionId, "other", CLOSE_REASON_KICKED, true),
                  0);
        client_.onSessionClose = nullptr;
        worker.join();
    }
};

static void test_rumble_stopSurvivesContention() {
    TEST("rumble: a stop received under contention supersedes held rumble");
    ContendedRumbleFixture f;
    RumbleReport start{};
    start.strongMagnitude = 40000;
    f.backend_.fireRumble(f.serial_, start);
    f.contend();
    EXPECT_EQ(f.client_.rumbleCalls, 2);
    EXPECT_EQ(f.client_.lastRumble.strongMagnitude, 0);
    EXPECT_EQ(f.svc_.refreshRumble(), 0);
    EXPECT_EQ(f.client_.rumbleCalls, 2);
}

static void test_rumble_latestNotificationWins() {
    TEST("rumble: a newer notification supersedes one received under contention");
    ContendedRumbleFixture f;
    f.latest_.strongMagnitude = 50000;
    f.contend();
    EXPECT_EQ(f.client_.rumbleCalls, 1);
    f.backend_.fireRumble(f.serial_, RumbleReport{});
    EXPECT_EQ(f.client_.rumbleCalls, 2);
    EXPECT_EQ(f.client_.lastRumble.strongMagnitude, 0);
    EXPECT_EQ(f.svc_.refreshRumble(), 0);
}

static void test_rumble_contendedDurationIsPreserved() {
    TEST("rumble: a notification received under contention keeps both motors and its duration");
    ContendedRumbleFixture f;
    f.latest_.strongMagnitude = 35000;
    f.latest_.weakMagnitude = 25000;
    f.durationMs_ = 73;
    f.contend();
    EXPECT_EQ(f.client_.rumbleCalls, 1);
    EXPECT_EQ(f.client_.lastRumble.strongMagnitude, 35000);
    EXPECT_EQ(f.client_.lastRumble.weakMagnitude, 25000);
    EXPECT_EQ(f.client_.lastRumble.durationMs, 73);
}

static void test_rumble_retiredSerialDiscardsPendingState() {
    TEST("rumble: retired controller notifications never reach its replacement");
    ContendedRumbleFixture f;
    std::vector<ControllerDescriptor> occupied;
    occupied.reserve(MAX_BACKEND_CONTROLLERS - 1);
    for (uint8_t slot = 0; slot < MAX_BACKEND_CONTROLLERS - 1; slot++) {
        occupied.push_back(makeDesc(slot));
    }
    const auto blocker = upsert(f.svc_, occupied, "occupied", "Occupied");
    EXPECT(blocker.ok);
    EXPECT_EQ(f.svc_.availableSlots(), 0);
    f.latest_.strongMagnitude = 50000;
    f.contend();
    EXPECT_EQ(f.client_.rumbleCalls, 1);
    EXPECT_EQ(f.client_.lastRumbleConnToken, f.session_.token);
    EXPECT_EQ(f.svc_.closeSessionById(f.session_.connectionId, "dev1", CLOSE_REASON_KICKED, false),
              1);
    const auto replacement = upsert(f.svc_, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION, CAP_RUMBLE)});
    EXPECT(replacement.ok);
    EXPECT_EQ(f.backend_.pluggedSerials.back(), f.serial_);
    EXPECT_EQ(f.svc_.refreshRumble(), 0);
    EXPECT_EQ(f.client_.rumbleCalls, 1);
    EXPECT(f.client_.lastRumbleConnToken != replacement.token);
}

static RumbleReport motorLevel(uint16_t strong, uint16_t weak = 0) {
    RumbleReport report{};
    report.strongMagnitude = strong;
    report.weakMagnitude = weak;
    return report;
}

struct RumbleDuringPlug {
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc{vigem, client, log};
    SessionUpsertResult session = upsert(svc, {});

    RumbleDuringPlug() { svc.updatePostDecryptV4(session.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT); }

    void writeWhilePlugging(std::vector<RumbleReport> writes) {
        vigem.onPlugged = [this, writes = std::move(writes)](uint32_t serial) {
            for (const RumbleReport& report : writes) vigem.fireRumble(serial, report);
        };
    }

    void plug(uint8_t type = CONTROLLER_TYPE_XBOX) {
        ControllerApplyResult applied;
        uint16_t epoch = 0;
        EXPECT(svc.applyController(session.connectionId, "dev1", makeDesc(0, type, CAP_RUMBLE),
                                   applied, epoch));
        vigem.onPlugged = nullptr;
    }
};

static void test_rumble_betweenPlugAndPublishReachesTheClientAtPublish() {
    TEST("rumble: a level written between a pad's plug and its publish reaches the client at the "
         "publish");
    RumbleDuringPlug f;
    f.writeWhilePlugging({motorLevel(40000, 12000)});
    f.plug();
    EXPECT_EQ(f.client.rumbleCalls, 1);
    EXPECT_EQ(f.client.deliveredRumbles, 1);
    EXPECT_EQ(f.client.lastRumbleConnToken, f.session.token);
    EXPECT_EQ((int)f.client.lastRumbleCtrlIdx, 0);
    EXPECT_EQ((int)f.client.lastRumble.strongMagnitude, 40000);
    EXPECT_EQ((int)f.client.lastRumble.weakMagnitude, 12000);
    EXPECT_EQ((int)f.client.lastRumble.durationMs, (int)RUMBLE_WIRE_DURATION_MS);
}

static void test_rumble_newestLevelBeforePublishWins() {
    TEST("rumble: of several levels written before the publish, only the newest is forwarded");
    RumbleDuringPlug f;
    f.writeWhilePlugging({motorLevel(1000), motorLevel(2000, 300)});
    f.plug();
    EXPECT_EQ(f.client.rumbleCalls, 1);
    EXPECT_EQ((int)f.client.lastRumble.strongMagnitude, 2000);
    EXPECT_EQ((int)f.client.lastRumble.weakMagnitude, 300);
}

static void test_rumble_stopBeforePublishForwardsNothing() {
    TEST("rumble: a level stopped again before the publish forwards nothing");
    RumbleDuringPlug f;
    f.writeWhilePlugging({motorLevel(40000), motorLevel(0)});
    f.plug();
    EXPECT_EQ(f.client.rumbleCalls, 0);
}

static void test_rumble_levelCarriedAcrossPublishIsHeldRumble() {
    TEST("rumble: the level carried across the publish is the pad's held level afterwards");
    RumbleDuringPlug f;
    f.writeWhilePlugging({motorLevel(40000)});
    f.plug();
    const uint32_t serial = f.vigem.pluggedSerials.back();
    EXPECT_EQ(f.client.rumbleCalls, 1);
    f.vigem.fireRumble(serial, motorLevel(40000));
    EXPECT_EQ(f.client.rumbleCalls, 1);
    f.vigem.fireRumble(serial, RumbleReport{});
    EXPECT_EQ(f.client.rumbleCalls, 2);
    EXPECT_EQ((int)f.client.lastRumble.strongMagnitude, 0);
}

static void test_rumble_betweenPlugAndPublishOfAReplugReachesTheClient() {
    TEST("rumble: a level written while a replug's new pad plugs reaches the client at the "
         "publish");
    RumbleDuringPlug f;
    f.plug(CONTROLLER_TYPE_XBOX);
    EXPECT_EQ(f.client.rumbleCalls, 0);
    f.writeWhilePlugging({motorLevel(25000)});
    f.plug(CONTROLLER_TYPE_PLAYSTATION);
    EXPECT_EQ(f.client.rumbleCalls, 1);
    EXPECT_EQ((int)f.client.lastRumble.strongMagnitude, 25000);
}

static void test_rumble_betweenPlugAndPublishOfAFreshSessionIsRefreshedOnceReachable() {
    TEST("rumble: a level written while a fresh session's pad plugs reaches the client once it "
         "can be reached");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    vigem.onPlugged = [&vigem](uint32_t serial) { vigem.fireRumble(serial, motorLevel(30000)); };
    const auto session = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    vigem.onPlugged = nullptr;
    EXPECT_EQ(client.deliveredRumbles, 0);

    svc.updatePostDecryptV4(session.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    std::this_thread::sleep_for(std::chrono::milliseconds(RUMBLE_REFRESH_MS + 20));
    EXPECT(svc.refreshRumble() >= 1);
    EXPECT_EQ(client.deliveredRumbles, 1);
    EXPECT_EQ(client.lastRumbleConnToken, session.token);
    EXPECT_EQ((int)client.lastRumble.strongMagnitude, 30000);
}

static void test_rumble_levelCarriedAcrossARekeyIsSentOnlyOnceTheSlotHoldsTheNewToken() {
    TEST("rumble: a level carried across a re-keying PUT is sent only once the slot holds the "
         "session's new token");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto first = upsert(svc, {});
    svc.updatePostDecryptV4(first.token, 1, CLIENT_IPV4_NBO, CLIENT_PORT);
    std::vector<std::pair<uint32_t, uint32_t>> tokens;
    client.onRumble = [&tokens](const Connection& conn) {
        tokens.emplace_back(conn.token, conn.hot->token.load(std::memory_order_acquire));
    };
    vigem.onPlugged = [&vigem](uint32_t serial) { vigem.fireRumble(serial, motorLevel(30000)); };
    const auto second = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    vigem.onPlugged = nullptr;
    EXPECT(second.token != first.token);
    EXPECT_EQ(tokens.size(), size_t{1});
    if (tokens.size() == 1) {
        EXPECT_EQ(tokens[0].first, second.token);
        EXPECT_EQ(tokens[0].second, second.token);
    }
}

static void test_rumble_levelOnAFreeSerialIsNotInherited() {
    TEST("rumble: a level written for a serial no pad holds is not inherited by the pad plugged "
         "on it later");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    vigem.fireRumble(1, motorLevel(50000));
    const auto session = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    EXPECT(session.ok);
    EXPECT_EQ(vigem.pluggedSerials.back(), 1u);
    EXPECT_EQ(client.rumbleCalls, 0);
    EXPECT_EQ(svc.refreshRumble(), 0);
}

// The Test button (core/feedback_test.h): the plan, the bytes, and the burst
// SessionService sends through the client port.
using satellite::FEEDBACK_LANES;
using satellite::FeedbackLane;
using satellite::FeedbackTestPlan;

static const uint16_t ALL_FEEDBACK_CAPS = bits::low16(
    bits::u32(CAP_RUMBLE) | CAP_LIGHTBAR | CAP_PLAYER_LEDS | CAP_TRIGGER_EFFECTS | CAP_MIC);

static std::vector<FeedbackLane> everyLane() {
    std::vector<FeedbackLane> lanes;
    for (const auto& info : FEEDBACK_LANES) lanes.push_back(info.lane);
    return lanes;
}

static void test_feedbackTest_plan() {
    TEST("test plan: every lane the caps claim is sent, in table order");
    FeedbackTestPlan plan = satellite::planFeedbackTest(ALL_FEEDBACK_CAPS, everyLane());
    EXPECT(plan.sent == everyLane());
    EXPECT(plan.skipped.empty());

    TEST("test plan: lanes the caps do not claim are skipped");
    plan = satellite::planFeedbackTest(0, everyLane());
    EXPECT(plan.sent.empty());
    EXPECT(plan.skipped == everyLane());

    TEST("test plan: a lane not asked for is neither sent nor skipped");
    plan = satellite::planFeedbackTest(ALL_FEEDBACK_CAPS,
                                       {FeedbackLane::Lightbar, FeedbackLane::Rumble});
    EXPECT((plan.sent == std::vector<FeedbackLane>{FeedbackLane::Rumble, FeedbackLane::Lightbar}));
    EXPECT(plan.skipped.empty());

    TEST("test plan: a lane asked for twice goes out once");
    plan = satellite::planFeedbackTest(CAP_RUMBLE, {FeedbackLane::Rumble, FeedbackLane::Rumble});
    EXPECT((plan.sent == std::vector<FeedbackLane>{FeedbackLane::Rumble}));
}

static void test_feedbackTest_names_and_bytes() {
    TEST("test lanes: every lane reads back from its name, and an unknown name does not");
    for (const auto& info : FEEDBACK_LANES) {
        FeedbackLane parsed = FeedbackLane::TriggerEffects;
        EXPECT(satellite::parseFeedbackLane(info.name, parsed));
        EXPECT(parsed == info.lane);
        EXPECT_EQ(std::string(satellite::feedbackLaneName(info.lane)), std::string(info.name));
    }
    FeedbackLane unused = FeedbackLane::Rumble;
    EXPECT(!satellite::parseFeedbackLane("speaker", unused));
    EXPECT(!satellite::parseFeedbackLane("micLed", unused));

    TEST("test bytes: rumble at half on both motors for 500 ms");
    const RumbleReport r = satellite::testRumbleReport();
    EXPECT_EQ(r.strongMagnitude, uint16_t{0x8000});
    EXPECT_EQ(r.weakMagnitude, uint16_t{0x8000});
    EXPECT_EQ(r.durationMs, uint16_t{500});

    TEST("test bytes: a mild constant resistance on both triggers, the rest zero");
    const TriggerEffectsReport t = satellite::testTriggerEffectsReport();
    TriggerEffectsReport expected{};
    expected.left[0] = expected.right[0] = 0x01;
    expected.left[2] = expected.right[2] = 0x40;
    EXPECT((t == expected));
}

static void test_feedbackTest_parseLanes() {
    using satellite::Json;
    std::vector<FeedbackLane> lanes;
    std::string bad;

    TEST("test lanes: the body's lanes array reads as lanes, in its order");
    Json body = Json::parse(R"({"lanes":["triggerEffects","rumble"]})");
    EXPECT(satellite::parseFeedbackLanes(body, lanes, bad));
    EXPECT(
        (lanes == std::vector<FeedbackLane>{FeedbackLane::TriggerEffects, FeedbackLane::Rumble}));

    TEST("test lanes: an empty array is an empty request");
    EXPECT(satellite::parseFeedbackLanes(Json::parse(R"({"lanes":[]})"), lanes, bad));
    EXPECT(lanes.empty());

    TEST("test lanes: no lanes array, or a lane nobody defined, is refused and named");
    EXPECT(!satellite::parseFeedbackLanes(Json::parse("{}"), lanes, bad));
    EXPECT(!satellite::parseFeedbackLanes(Json::parse(R"({"lanes":"rumble"})"), lanes, bad));
    EXPECT(!satellite::parseFeedbackLanes(Json::parse(R"({"lanes":["rumble","speaker"]})"), lanes,
                                          bad));
    EXPECT_EQ(bad, std::string("speaker"));
    EXPECT(!satellite::parseFeedbackLanes(Json::parse(R"({"lanes":[3]})"), lanes, bad));
}

static uint32_t serialOf(SessionService& svc, uint8_t index) {
    const auto snap = svc.getConnectionsSnapshot();
    for (const auto& c : snap.connections[0].controllers) {
        if (c.index == index) return c.serial;
    }
    return 0;
}

static const SessionService::ConnectionSnapshot::CtrlInfo*
ctrlInfo(const SessionService::ConnectionsSnapshot& snap, uint8_t index) {
    for (const auto& c : snap.connections[0].controllers) {
        if (c.index == index) return &c;
    }
    return nullptr;
}

static void test_testController_sendsClaimedLanes() {
    TEST("test burst: each claimed lane leaves once as its existing message");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(1, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 1, everyLane(), plan));
    EXPECT(plan.sent == everyLane());
    EXPECT_EQ(client.rumbleCalls, 1);
    EXPECT_EQ((int)client.lastRumbleCtrlIdx, 1);
    EXPECT_EQ(client.lastRumble.strongMagnitude, uint16_t{0x8000});
    EXPECT_EQ(client.lastRumble.weakMagnitude, uint16_t{0x8000});
    EXPECT_EQ(client.lastRumble.durationMs, uint16_t{500});
    EXPECT_EQ(client.lightbarCalls, 1);
    EXPECT_EQ((int)client.lastLightbarR, 255);
    EXPECT_EQ((int)client.lastLightbarG, 255);
    EXPECT_EQ((int)client.lastLightbarB, 255);
    EXPECT_EQ(client.playerLedsCalls, 1);
    EXPECT_EQ((int)client.lastPlayerLeds, 1);
    EXPECT_EQ(client.triggerEffectsCalls, 1);
    EXPECT((client.lastTriggerEffects == satellite::testTriggerEffectsReport()));

    TEST("test burst: a lane the descriptor did not claim is skipped and never sent");
    MockClient client2;
    SessionService svc2(vigem, client2, log);
    const auto r2 = upsert(svc2, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)}, "dev2");
    FeedbackTestPlan plan2;
    EXPECT(svc2.testController(r2.connectionId, 0, everyLane(), plan2));
    EXPECT((plan2.sent == std::vector<FeedbackLane>{FeedbackLane::Rumble}));
    EXPECT_EQ(plan2.skipped.size(), size_t{3});
    EXPECT_EQ(client2.rumbleCalls, 1);
    EXPECT_EQ(client2.lightbarCalls + client2.playerLedsCalls + client2.triggerEffectsCalls +
                  client2.micLedCalls,
              0);
}

static void test_testController_unknownTargets() {
    TEST("test burst: an unknown connection or an empty slot is not found and sends nothing");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    FeedbackTestPlan plan;
    EXPECT(!svc.testController("conn_nothere", 0, everyLane(), plan));
    EXPECT(!svc.testController(r.connectionId, 3, everyLane(), plan));
    EXPECT_EQ(client.rumbleCalls + client.lightbarCalls, 0);
}

static void test_testController_leavesGameStateAlone() {
    TEST("test burst: the game's light bar and last output stay what the game wrote");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    const uint32_t serial = serialOf(svc, 0);
    vigem.fireLightbar(serial, 255, 0, 0);
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    const auto snap = svc.getConnectionsSnapshot();
    const auto* info = ctrlInfo(snap, 0);
    EXPECT(info != nullptr);
    if (info == nullptr) return;
    EXPECT_EQ((int)info->lightbarR, 255);
    EXPECT_EQ((int)info->lightbarG, 0);
    EXPECT(info->lastGameOutput == GameOutputKind::Lightbar);
}

// What a game set before a Test burst, for the give-back tests.
struct GameFeedbackState {
    TriggerEffectsReport trigger{};
    uint8_t ledMask = 0x04;
    uint8_t micLed = MIC_LED_STATE_ON;
    GameFeedbackState() {
        trigger.left[0] = 0x02;
        trigger.right[0] = 0x02;
    }
};

static void fireGameState(MockViGem& vigem, uint32_t serial, const GameFeedbackState& game) {
    vigem.fireLightbar(serial, 0, 0, 255);
    vigem.firePlayerLeds(serial, game.ledMask);
    vigem.fireTriggerEffects(serial, game.trigger);
    vigem.fireMicLed(serial, game.micLed);
}

static void expectClientHoldsGameState(const MockClient& client, const GameFeedbackState& game) {
    EXPECT_EQ((int)client.lastLightbarR, 0);
    EXPECT_EQ((int)client.lastLightbarG, 0);
    EXPECT_EQ((int)client.lastLightbarB, 255);
    EXPECT_EQ((int)client.lastPlayerLeds, (int)game.ledMask);
    EXPECT((client.lastTriggerEffects == game.trigger));
    EXPECT_EQ((int)client.lastMicLedState, (int)game.micLed);
}

static void test_testController_givesTheGameStateBack() {
    TEST("test burst: when the hold ends the client gets back each state the game last sent");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    const uint32_t serial = serialOf(svc, 0);
    const GameFeedbackState game;
    fireGameState(vigem, serial, game);
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    EXPECT_EQ((int)client.lastLightbarR, 255);
    svc.refreshRumble();
    EXPECT_EQ((int)client.lastLightbarR, 255);
    svc.endFeedbackTestHoldForTest(r.token, 0);
    svc.refreshRumble();
    expectClientHoldsGameState(client, game);

    TEST("test burst: the give-back is sent once, not on every later tick");
    const int sends = client.lightbarCalls + client.playerLedsCalls + client.triggerEffectsCalls +
                      client.micLedCalls;
    svc.refreshRumble();
    EXPECT_EQ(client.lightbarCalls + client.playerLedsCalls + client.triggerEffectsCalls +
                  client.micLedCalls,
              sends);
}

static void test_testController_gameRewriteDuringTheHold() {
    TEST("test burst: the game rewriting its same state during the hold still gets it back");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    const uint32_t serial = serialOf(svc, 0);
    const GameFeedbackState game;
    fireGameState(vigem, serial, game);
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    fireGameState(vigem, serial, game);
    svc.endFeedbackTestHoldForTest(r.token, 0);
    svc.refreshRumble();
    expectClientHoldsGameState(client, game);

    TEST("test burst: a new game value during the hold is held back, then given back");
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    vigem.fireLightbar(serial, 0, 128, 0);
    EXPECT_EQ((int)client.lastLightbarR, 255);
    EXPECT_EQ((int)client.lastLightbarG, 255);
    svc.endFeedbackTestHoldForTest(r.token, 0);
    svc.refreshRumble();
    EXPECT_EQ((int)client.lastLightbarR, 0);
    EXPECT_EQ((int)client.lastLightbarG, 128);
    EXPECT_EQ((int)client.lastLightbarB, 0);
}

static void test_testController_untouchedSurfacesGoIdle() {
    TEST("test burst: a surface the game never set goes back to off");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    svc.endFeedbackTestHoldForTest(r.token, 0);
    svc.refreshRumble();
    EXPECT_EQ(client.lightbarCalls, 2);
    EXPECT_EQ((int)client.lastLightbarR + client.lastLightbarG + client.lastLightbarB, 0);
    EXPECT_EQ(client.playerLedsCalls, 2);
    EXPECT_EQ((int)client.lastPlayerLeds, 0);
    EXPECT_EQ(client.triggerEffectsCalls, 2);
    EXPECT((client.lastTriggerEffects == TriggerEffectsReport{}));

    TEST("test burst: a surface the test did not hold keeps following the game");
    MockClient client2;
    SessionService svc2(vigem, client2, log);
    const auto r2 =
        upsert(svc2, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)}, "dev2");
    const uint32_t serial2 = serialOf(svc2, 0);
    EXPECT(svc2.testController(r2.connectionId, 0, {FeedbackLane::Lightbar}, plan));
    vigem.firePlayerLeds(serial2, 0x08);
    EXPECT_EQ(client2.playerLedsCalls, 1);
    EXPECT_EQ((int)client2.lastPlayerLeds, 0x08);
    svc2.endFeedbackTestHoldForTest(r2.token, 0);
    svc2.refreshRumble();
    EXPECT_EQ(client2.playerLedsCalls, 1);
}

// The mic lamp also mutes the pad's microphone on a client: a test's lamp write
// would undo a mute the user made, the reason the replay skips the lamp too.
static void test_testController_leavesTheMicLampAlone() {
    TEST("test burst: a client that claims mic gets no MIC_LED, the game having set the lamp");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    vigem.fireMicLed(serialOf(svc, 0), MIC_LED_STATE_ON);
    const int lampsBefore = client.micLedCalls;
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    EXPECT_EQ(client.micLedCalls, lampsBefore);
    svc.endFeedbackTestHoldForTest(r.token, 0);
    svc.refreshRumble();
    EXPECT_EQ(client.micLedCalls, lampsBefore);

    TEST("test burst: a client that claims mic gets no MIC_LED, the game never having set it");
    MockClient client2;
    SessionService svc2(vigem, client2, log);
    const auto r2 =
        upsert(svc2, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)}, "dev2");
    EXPECT(svc2.testController(r2.connectionId, 0, everyLane(), plan));
    EXPECT_EQ(client2.micLedCalls, 0);
    svc2.endFeedbackTestHoldForTest(r2.token, 0);
    svc2.refreshRumble();
    EXPECT_EQ(client2.micLedCalls, 0);
}

static void test_testController_gameLampDuringTheHoldGoesOut() {
    TEST("test burst: a game's lamp write during the hold on the other lanes reaches the client");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    const int lampsBefore = client.micLedCalls;
    vigem.fireMicLed(serialOf(svc, 0), MIC_LED_STATE_ON);
    EXPECT_EQ(client.micLedCalls, lampsBefore + 1);
    EXPECT_EQ((int)client.lastMicLedState, (int)MIC_LED_STATE_ON);
}

static void test_sessionLogLines_carryTheConnectionId() {
    TEST("session log: every line naming a connection also names its connection id");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, ALL_FEEDBACK_CAPS)});
    FeedbackTestPlan plan;
    EXPECT(svc.testController(r.connectionId, 0, everyLane(), plan));
    upsert(svc, {});
    EXPECT(svc.closeSessionById(r.connectionId, "", CLOSE_REASON_KICKED, false) >= 0);
    int naming = 0;
    for (const std::string& line : log.messages) {
        if (line.find("TestDevice") == std::string::npos) continue;
        naming++;
        const bool carriesId = line.find("(" + r.connectionId + ")") != std::string::npos;
        if (!carriesId) std::cerr << "  without the id: " << line << "\n";
        EXPECT(carriesId);
    }
    EXPECT(naming >= 4);
}

static int64_t wallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

static void test_lastGameOutput_recordsEachKind() {
    TEST("last game output: none until the game writes");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_RUMBLE | CAP_MIC)});
    const uint32_t serial = serialOf(svc, 0);
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* info = ctrlInfo(snap, 0);
        EXPECT(info != nullptr && info->lastGameOutput == GameOutputKind::None);
        EXPECT(info != nullptr && info->lastGameOutputAtMs == 0);
        EXPECT(info != nullptr && info->caps == (CAP_RUMBLE | CAP_MIC));
    }

    struct Write {
        GameOutputKind kind;
        std::function<void()> fire;
    };
    RumbleReport rumble;
    rumble.strongMagnitude = 1000;
    const std::vector<Write> writes = {
        {GameOutputKind::Rumble, [&] { vigem.fireRumble(serial, rumble); }},
        {GameOutputKind::Lightbar, [&] { vigem.fireLightbar(serial, 1, 2, 3); }},
        {GameOutputKind::TriggerEffects,
         [&] { vigem.fireTriggerEffects(serial, makeTriggerEffects(0x21, 0x26)); }},
        {GameOutputKind::PlayerLeds, [&] { vigem.firePlayerLeds(serial, 0x04); }},
        {GameOutputKind::MicLed, [&] { vigem.fireMicLed(serial, MIC_LED_STATE_ON); }},
    };
    for (const Write& w : writes) {
        TEST(std::string("last game output: a ") + gameOutputName(w.kind) +
             " write is recorded with its time, cap or not");
        const int64_t before = wallMs();
        w.fire();
        const int64_t after = wallMs();
        const auto snap = svc.getConnectionsSnapshot();
        const auto* info = ctrlInfo(snap, 0);
        EXPECT(info != nullptr);
        if (info == nullptr) continue;
        EXPECT(info->lastGameOutput == w.kind);
        EXPECT(info->lastGameOutputAtMs >= before && info->lastGameOutputAtMs <= after);
    }

    TEST("last game output: a write the wire coalesces away is still what the game sent");
    vigem.fireRumble(serial, rumble);
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* info = ctrlInfo(snap, 0);
        EXPECT(info != nullptr && info->lastGameOutput == GameOutputKind::Rumble);
    }

    TEST("last game output: a stray serial records nothing");
    vigem.fireLightbar(9999, 9, 9, 9);
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* info = ctrlInfo(snap, 0);
        EXPECT(info != nullptr && info->lastGameOutput == GameOutputKind::Rumble);
    }
}

static void test_gameOutput_countsEveryLaneWithItsLastValue() {
    TEST("game output: each lane counts every write, coalesced or not, with its last value");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE, CAP_RUMBLE)});
    const uint32_t serial = serialOf(svc, 0);
    RumbleReport rumble;
    rumble.strongMagnitude = 32768;
    rumble.weakMagnitude = 12;
    vigem.fireRumble(serial, rumble);
    vigem.fireRumble(serial, rumble);
    vigem.fireLightbar(serial, 0, 0, 255);
    vigem.fireTriggerEffects(serial, makeTriggerEffects(0x21, 0x26));
    vigem.firePlayerLeds(serial, 0x05);
    vigem.firePlayerLeds(serial, 0x05);
    vigem.firePlayerLeds(serial, 0x01);
    vigem.fireMicLed(serial, MIC_LED_STATE_PULSE);
    const auto snap = svc.getConnectionsSnapshot();
    const auto* info = ctrlInfo(snap, 0);
    EXPECT(info != nullptr);
    if (info == nullptr) return;
    const GameOutputRecord& out = info->output;
    EXPECT_EQ(out.rumble.count, uint64_t{2});
    EXPECT_EQ(out.rumbleStrong, uint16_t{32768});
    EXPECT_EQ(out.rumbleWeak, uint16_t{12});
    EXPECT(out.rumble.atMs > 0);
    EXPECT_EQ(out.lightbar.count, uint64_t{1});
    EXPECT_EQ((int)out.lightbarB, 255);
    EXPECT_EQ(out.triggerEffects.count, uint64_t{1});
    EXPECT(out.triggers == makeTriggerEffects(0x21, 0x26));
    EXPECT_EQ(out.playerLeds.count, uint64_t{3});
    EXPECT_EQ((int)out.playerLedsMask, 0x01);
    EXPECT_EQ(out.micLed.count, uint64_t{1});
    EXPECT_EQ(out.micLedState, MIC_LED_STATE_PULSE);

    TEST("game output: a replug starts the counts again");
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX, CAP_RUMBLE)});
    const auto after = svc.getConnectionsSnapshot();
    const auto* replugged = ctrlInfo(after, 0);
    EXPECT(replugged != nullptr && replugged->output.rumble.count == 0);
    EXPECT(replugged != nullptr && replugged->output.playerLeds.count == 0);
}

static void test_input_countsFramesPerPadAndSamplesARate() {
    TEST("input: each pad counts the frames it was handed, and none of another pad's");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const auto r = upsert(svc, {makeDesc(0), makeDesc(1)});
    for (int i = 0; i < 30; i++) EXPECT(svc.handleGamepadData(r.token, 0, InputReport{}));
    for (int i = 0; i < 5; i++) EXPECT(svc.handleGamepadData(r.token, 1, InputReport{}));
    EXPECT(!svc.handleGamepadData(r.token, 7, InputReport{}));
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* first = ctrlInfo(snap, 0);
        const auto* second = ctrlInfo(snap, 1);
        EXPECT(first != nullptr && first->input.frames == 30);
        EXPECT(second != nullptr && second->input.frames == 5);
        EXPECT(first != nullptr && first->input.rateHz == 0);
        EXPECT(first != nullptr && first->input.lastAtMs == 0);
    }

    TEST("input: the maintenance sample turns the frames into a rate and a last arrival");
    const int64_t now = wallMs();
    svc.sampleInputActivity(now + 1000);
    for (int i = 0; i < 50; i++) EXPECT(svc.handleGamepadData(r.token, 0, InputReport{}));
    svc.sampleInputActivity(now + 1500);
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* first = ctrlInfo(snap, 0);
        const auto* second = ctrlInfo(snap, 1);
        EXPECT(first != nullptr && first->input.frames == 80);
        EXPECT(first != nullptr && first->input.rateHz == 100);
        EXPECT(first != nullptr && first->input.lastAtMs == now + 1500);
        EXPECT(second != nullptr && second->input.lastAtMs == now + 1000);
        EXPECT(second != nullptr && second->input.rateHz == 0);
    }

    TEST("input: a replug counts from zero again");
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION), makeDesc(1)});
    const auto snap = svc.getConnectionsSnapshot();
    const auto* replugged = ctrlInfo(snap, 0);
    EXPECT(replugged != nullptr && replugged->input.frames == 0);
    EXPECT(replugged != nullptr && replugged->input.rateHz == 0);
}

static void test_snapshot_requestedTypeCompositeAndPlugTime() {
    TEST("snapshot: a failed replug shows the type asked for beside the one in force");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    SessionService svc(vigem, client, log);
    const int64_t before = wallMs();
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_XBOX)});
    const int64_t after = wallMs();
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* info = ctrlInfo(snap, 0);
        EXPECT(info != nullptr && info->requestedType == CONTROLLER_TYPE_XBOX);
        EXPECT(info != nullptr && info->pluggedAtMs >= before && info->pluggedAtMs <= after);
        EXPECT(info != nullptr && !info->composite);
    }
    vigem.pluginReturnVal = false;
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_PLAYSTATION)});
    {
        const auto snap = svc.getConnectionsSnapshot();
        const auto* info = ctrlInfo(snap, 0);
        EXPECT(info != nullptr && info->requestedType == CONTROLLER_TYPE_PLAYSTATION);
        EXPECT(info != nullptr && info->controllerType == CONTROLLER_TYPE_XBOX);
    }

    TEST("snapshot: composite is the backend's word that the persona carries audio");
    vigem.pluginReturnVal = true;
    upsert(svc, {makeDesc(0, CONTROLLER_TYPE_DUALSENSE)});
    vigem.audioPersonaSet.insert(serialOf(svc, 0));
    const auto snap = svc.getConnectionsSnapshot();
    const auto* info = ctrlInfo(snap, 0);
    EXPECT(info != nullptr && info->composite);
    EXPECT(info != nullptr && info->requestedType == CONTROLLER_TYPE_DUALSENSE);
}

static void test_uptime_countsFromConstruction() {
    TEST("uptime: whole seconds since the service was built, 0 at first");
    MockViGem vigem;
    MockClient client;
    MockLog log;
    const SessionService svc(vigem, client, log);
    EXPECT_EQ(svc.uptimeSeconds(), int64_t{0});
}

int main() {
    return satellite::test::runMain("test_session_service", [] {
        test_feedbackTest_plan();
        test_feedbackTest_names_and_bytes();
        test_feedbackTest_parseLanes();
        test_testController_sendsClaimedLanes();
        test_testController_unknownTargets();
        test_testController_leavesGameStateAlone();
        test_testController_givesTheGameStateBack();
        test_testController_gameRewriteDuringTheHold();
        test_testController_untouchedSurfacesGoIdle();
        test_testController_leavesTheMicLampAlone();
        test_testController_gameLampDuringTheHoldGoesOut();
        test_sessionLogLines_carryTheConnectionId();
        test_lastGameOutput_recordsEachKind();
        test_gameOutput_countsEveryLaneWithItsLastValue();
        test_input_countsFramesPerPadAndSamplesARate();
        test_snapshot_requestedTypeCompositeAndPlugTime();
        test_uptime_countsFromConstruction();
        test_pointer_closeReleasesButtons();
        test_pointer_timeoutReleasesButtons();
        test_pointer_shutdownReleasesButtons();
        test_pointer_removeReleasesButtons();
        test_pointer_modesReleaseButtons();
        test_pointer_grantRevocationReleasesButtons();
        test_pointer_rotationReanchorsGesture();
        test_pointer_omittedSlotReleasesButtons();
        test_pointer_rejectedReplugPreservesOwnership();
        test_pointer_sharedOwnershipSurvivesRelease();
        test_pointer_twoSlotsOwnButtonsIndependently();
        test_pointer_replugReleasesButtons();
        test_pointer_failedReleaseRetriesDuringMaintenance();
        test_pointer_framesInjectInOrderOnThePointerThread();
        test_maintenance_driverRecheckReachesTheBackend();
        test_pointer_refusedFrameRetriesDuringMaintenance();
        test_pointer_nothingButThePointerThreadInjects();
        test_receivePath_mouseFramesNeverWaitForTheServiceLock();
        test_rumble_stopSurvivesContention();
        test_rumble_latestNotificationWins();
        test_rumble_retiredSerialDiscardsPendingState();
        test_rumble_contendedDurationIsPreserved();
        test_rumble_betweenPlugAndPublishReachesTheClientAtPublish();
        test_rumble_newestLevelBeforePublishWins();
        test_rumble_stopBeforePublishForwardsNothing();
        test_rumble_levelCarriedAcrossPublishIsHeldRumble();
        test_rumble_betweenPlugAndPublishOfAReplugReachesTheClient();
        test_rumble_betweenPlugAndPublishOfAFreshSessionIsRefreshedOnceReachable();
        test_rumble_levelCarriedAcrossARekeyIsSentOnlyOnceTheSlotHoldsTheNewToken();
        test_rumble_levelOnAFreeSerialIsNotInherited();
        test_upsert_createsSession();
        test_upsert_connectionIdIsConnAndEightHexDigits();
        test_upsert_recordsProtocolVersion();
        test_upsert_zeroControllerSessionIsValid();
        test_upsert_idempotent_stableConnectionId_rotatingToken();
        test_upsert_rotation_notifiesOldTokenReplaced();
        test_upsert_saltAndCounterRotate();
        test_replay_seenFlagStartsClear();
        test_replay_counterZeroMarksSeen();
        test_replay_gamepadPathMarksSeen();
        test_replay_rotationClearsSeen();
        test_upsert_keyDeriverIsUsed();
        test_upsert_defaultDeriverCopiesPairingKey();
        test_upsert_keyCopiedNotAliased();
        test_upsert_firstPlugCarriesFinalType();
        test_upsert_convergeRemovesAbsentSlots();
        test_upsert_convergeToZeroKeepsSession();
        test_upsert_addsNewSlots();
        test_upsert_duplicateIdxLastWins();
        test_upsert_invalidTypeReported();
        test_upsert_invalidIndexReported();
        test_upsert_backendUnavailable();
        test_upsert_pluginFailReleasesSerial();
        test_upsert_noSlots();
        test_upsert_partialSuccess();

        test_converge_typeFamilyChange_transactionalReplug();
        test_converge_replugFailure_keepsOldPad();
        test_converge_fullBus_fallsBackToUnplugFirst();
        test_converge_capsAndModeChange_noReplug();
        test_converge_sameDescriptorIsNoOp();

        test_upsert_dualSensePlugsWithDualSenseIdentity();
        test_upsert_dualSenseEdgePlugsItsOwnIdentity();
        test_converge_dualSenseToEdgeReplugs();
        test_upsert_switchProPlugsMotionNoTouchpad();
        test_converge_identityChangeReplugs_capsOnlyDoesNot();
        test_apply_unsupportedIdentityRejectedPriorPadIntact();

        test_epoch_bumpsOnTopologyChanges();
        test_epoch_bumpsOnFailedReplug();
        test_heartbeat_enrichedAck();
        test_heartbeat_invalidTokenIsNoOp();
        test_heartbeat_reflectsInvoluntaryLoss();
        test_heartbeat_ackReflectsLazyIdleBusLifecycle();
        test_heartbeat_closedBusWithActivePad();
        test_lostPad_isUnpluggedAndItsSlotVacated();
        test_lostPad_unconfirmedUnplugQuarantinesTheSerial();
        test_lostPad_aSerialNoSessionHoldsChangesNothing();
        test_disabledPad_keepsItsSlotAndShowsDisabled();

        test_applyController_standalone();
        test_applyController_scopedToOwner();
        test_removeController_slotOnly();
        test_sessionView_scopedAndComplete();

        test_mouseControl_grantedWhenSupported();
        test_mouseControl_deniedWhenUnsupported();
        test_mouseControl_notRequestedNotGranted();
        test_touchpad_mouseStreamDroppedWithoutGrant();
        test_mouseControl_rePutWithoutRequestRevokes();
        test_touchpad_refusedInjectionCountedAndLoggedOncePerRun();
        test_touchpad_idleFramesDoNotTouchTheRefusalRun();

        test_serials_roundRobinAvoidsInstantReuse();
        test_serials_quarantineOnUnplugFailure();
        test_serials_settledByTheBackendLeaveQuarantine();
        test_lostPad_isReadUnderTheTopologyLock();
        test_lostPad_nothingLostTakesNoLock();

        test_closeById_kick_notifiesBeforeTeardown();
        test_closeById_clientCloseNoNotify();
        test_closeById_scopeAndNotFound();
        test_closeForDevice_unpairClosesLiveSession();
        test_closeAll_broadcastsShutdownFirst();

        test_reap_honoursRestGraceWindow();
        test_reap_firesAfterGraceExpires();
        test_reap_recentPacketsKeepAlive();
        test_linkState_graceCountsAsActive();
        test_snapshot_notRespondingState();
        test_reap_logsASilentLinkOnceBeforeReaping();
        test_reap_inGraceSilenceIsNotLogged();

        test_snapshot_pluggedInFromAdapterTruth();
        test_snapshot_carriesIdentityAndEpoch();

        test_gamepadData_routesByType();
        test_gamepadData_guards();
        test_fusedHotPath();
        test_gamepadData_carriesExtendedButtons();
        test_fusedHotPath_guards();
        test_motionData_cachedAndForwarded();
        test_motionData_acceptedWithoutCapAndCachedOnDecline();
        test_battery_validation();
        test_touchpad_ds4ModeRoutesToPad();
        test_touchpad_offModeCachesOnly();
        test_touchpad_mouseMode_deltaAndAnchoring();
        test_touchpad_mouseMode_dtScaling();
        test_touchpad_mouseMode_duplicateTimestampNoMotion();
        test_touchpad_mouseMode_gapReanchors();
        test_touchpad_mouseMode_buttonLevel();
        test_touchpad_mouseMode_clickWithoutTouch();
        test_touchpad_mouseMode_extendedButtonsAndWheel();
        test_touchpad_mouseMode_wheelDuplicateSuppressed();
        test_touchpad_mouseMode_subPixelRemainder();
        test_replug_resetsStreamCaches();
        test_streamCaches_followThePadThroughReplug();
        test_streamCaches_survivePadUpdatesTheyDoNotDependOn();
        test_receivePath_streamsNeverWaitForTheServiceLock();
        test_receivePath_heartbeatNeverWaitsForTheServiceLock();
        test_heartbeat_publishedAckFollowsEveryTopologyChange();
        test_rumble_forwardsAndCoalesces();
        test_lightbar_gatedOnCap();
        test_triggerEffects_gatedOnCap();
        test_playerLeds_gatedOnCap();
        test_micAudio_gatedOnCap();
        test_micAudio_unknownControllerAndToken();
        test_micAudio_rateLimitIsPerController();
        test_micAudio_replugRestoresAllowance();
        test_micAudio_dropLoggedOncePerSessionPerCause();
        test_micLed_gatedOnCapAndCoalesced();
        test_speakerAudio_gatedOnCap();
        test_speakerAudio_exactSilenceIsNotSent();
        test_speakerAudio_anythingAudibleStillGoes();
        test_audioPolicy_defaultsToBothOn();
        test_audioPolicy_speakerOffStopsTheStream();
        test_audioPolicy_micOffDropsWithAReason();
        test_audioPolicy_directionsAreIndependent();
        test_micAudio_decodesRealPacketsToTheBackend();
        test_micAudio_aPadThatReadsAsGoneIsNotAMissingMicrophone();
        test_micAudio_aDisabledPadIsNotAMissingMicrophone();
        test_micAudio_withoutCodecAcceptsAndDrops();
        test_micAudio_gapConcealedAndReorderHealed();
        test_micAudio_streamsPastTheRateWindow();
        test_micAudio_seqWrapsMidStream();
        test_micAudio_codecStateIsPerControllerAndDiesWithThePad();
        test_micAudio_unboundSlotSubmitsNothing();
        test_micAudio_decodesOnTheMicWorker();
        test_micAudio_decoderFollowsThePlugGeneration();
        test_receivePath_micFramesNeverWaitForTheServiceLock();
        test_speakerAudio_oneWindowBecomesOneWirePacket();
        test_speakerAudio_partialBatchesBuffer();
        test_speakerAudio_seqIsPerControllerAndWraps();
        test_speakerAudio_encoderStateDiesWithThePad();
        test_speakerAudio_withoutCodecSendsNothing();
        test_hapticAudio_waveformToCapableSender();
        test_hapticAudio_reducedToRumbleForMotorSenders();
        test_hapticAudio_reductionReWindowsPartialBatches();
        test_hapticAudio_mixesWithHidRumbleByMax();
        test_hapticAudio_policyOffStopsBothRenderings();
        test_hapticAudio_independentOfSpeakerSwitch();
        test_mouseControl_disabledByHostAndLiveCutoff();
        test_mouseControl_snapshotReflectsLivePolicy();
        test_screenGrant_reasonsInOrder();
        test_screenGrant_onlyWhenAskedAtProtocol6();
        test_screenPolicy_movesTheSessionEpochBothWays();
        test_screenEpoch_heartbeatAnswersOnlyAnotherEpoch();
        test_screenEpoch_moveReachesEveryHolder();
        test_screenSessions_everyEndIsTold();
        test_pointer_v5_zeroControllerSession();
        test_pointer_refused_edgeTriggeredAndRateLimited();
        test_hapticAudio_countersTrackBothRenderings();
        test_audioLanes_encodeOutsideTheServiceLock();
        test_audioLanes_neverDropForTheServiceLock();
        test_audioLanes_followASerialToItsNextSession();
        test_rumble_heldLevelIsRefreshedBeforeTheClientStops();
        test_rumble_coalesceNeverOutlivesTheClientsCommand();
        test_rumble_hapticStreamThatEndsIsStoppedByTheHost();
        test_audioCounts_trackTheMicStream();
        test_audioCounts_separateSuppressedSilenceFromSentFrames();
        test_audioBackendCallbacks_neverDropUnderTheServiceLock();
        test_feedback_replugResetsCoalesce();
        test_backendCallbacks_waitForTheServiceLockAndDeliver();
        test_feedbackState_rotatedSessionGetsTheLightbarAgain();
        test_feedbackState_rotatedSessionGetsTriggerEffectsAndPlayerLedsAgain();
        test_feedbackState_micLampIsNotReplayedSinceItAlsoMutesTheMicrophone();
        test_feedbackState_rumbleIsNotReplayed();
        test_feedbackState_freshSessionGetsWhatWasSetBeforeItsFirstDatagram();
        test_feedbackState_onlyTheFirstDatagramResends();
        test_feedbackState_firstDatagramCarryingInputResends();
        test_feedbackState_firstDatagramByStringAddressResends();
        test_feedbackState_aCapTheRePutDroppedIsNotResent();
        test_feedbackState_withoutTheTriggerEffectsCapOnlyTriggerEffectsStayAway();
        test_feedbackState_withoutThePlayerLedsCapOnlyPlayerLedsStayAway();
        test_feedbackState_aCapTheRePutAddedBringsTheStateSetWhileItWasOff();
        test_feedbackState_aPadTheRePutRepluggedHasNothingToResend();
        test_feedbackState_aSlotTheRePutDroppedIsNotResent();

        test_concurrent_upsertCloseSnapshot();

        test_controllerTypeHelpers();
        test_applyResultNames();
        test_closeReasonNames();
        test_capabilityBits();
        test_wireConstants();
    });
}
