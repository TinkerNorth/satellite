// SPDX-License-Identifier: LGPL-3.0-or-later
// Fast (< 1 ms) deterministic unit tests for SessionService's 5 decomposed
// collaborators: SerialPool, TopologyPlanner, BackendFeedbackRouter,
// OutboundAudioRouter, and HotInputDispatcher.

#include "core/session/backend_feedback_router.h"
#include "core/session/hot_input_dispatcher.h"
#include "core/session/outbound_audio_router.h"
#include "core/session/serial_pool.h"
#include "core/session/topology_planner.h"

#include <atomic>
#include <cstring>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

namespace sess = satellite::session;

namespace {

int gPass = 0;
int gFail = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++gPass;
    } else {
        ++gFail;
        std::cerr << "FAIL: " << msg << "\n";
    }
}

class NullLog : public ILogPort {
  public:
    void logMsg(LogLevel, const std::string&, const std::string& msg) override {
        messages.push_back(msg);
    }
    std::vector<std::string> messages;
};

class StubGamepad : public IGamepadPort {
  public:
    bool busOpen = true;
    int inputCount = 0;
    int motionCount = 0;
    int batteryCount = 0;
    int touchpadCount = 0;
    uint32_t lastSerial = 0;

    bool ensureBusOpen() override {
        busOpen = true;
        return true;
    }
    void closeBus() override { busOpen = false; }
    bool isBusOpen() const override { return busOpen; }
    bool pluginDevice(uint32_t, GamepadIdentity) override { return true; }
    bool unplugDevice(uint32_t) override { return true; }
    bool submitReport(uint32_t serial, const GamepadReport&) override {
        lastSerial = serial;
        ++inputCount;
        return true;
    }
    bool submitMotion(uint32_t, const MotionReport&) override {
        ++motionCount;
        return true;
    }
    bool submitBattery(uint32_t, const BatteryReport&) override {
        ++batteryCount;
        return true;
    }
    bool submitTouchpad(uint32_t, const TouchpadReport&) override {
        ++touchpadCount;
        return true;
    }
    void setRumbleCallback(RumbleCallback) override {}
    bool supportsRelativeMouse() const override { return true; }
    bool supportsKeyboard() const override { return true; }
};

class StubClient : public IClientPort {
  public:
    int rumbleCount = 0;
    int lightbarCount = 0;
    int triggerCount = 0;
    int playerLedsCount = 0;
    int micLedCount = 0;
    int speakerCount = 0;
    int hapticCount = 0;
    int heartbeatCount = 0;
    RumbleReport lastRumble{};
    uint8_t lastR = 0, lastG = 0, lastB = 0;

    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {
        ++heartbeatCount;
    }
    void sendSessionClose(const Connection&, uint8_t) override {}
    void sendRumble(const Connection&, uint8_t, const RumbleReport& r) override {
        ++rumbleCount;
        lastRumble = r;
    }
    void sendRumbleEndpoint(const SessionEndpoint&, uint8_t, const RumbleReport& r) override {
        ++rumbleCount;
        lastRumble = r;
    }
    void sendLightbar(const Connection&, uint8_t, uint8_t r, uint8_t g, uint8_t b) override {
        ++lightbarCount;
        lastR = r;
        lastG = g;
        lastB = b;
    }
    void sendLightbarEndpoint(const SessionEndpoint&, uint8_t, uint8_t r, uint8_t g,
                              uint8_t b) override {
        ++lightbarCount;
        lastR = r;
        lastG = g;
        lastB = b;
    }
    void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {
        ++triggerCount;
    }
    void sendTriggerEffectsEndpoint(const SessionEndpoint&, uint8_t,
                                    const TriggerEffectsReport&) override {
        ++triggerCount;
    }
    void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override { ++playerLedsCount; }
    void sendPlayerLedsEndpoint(const SessionEndpoint&, uint8_t, uint8_t) override {
        ++playerLedsCount;
    }
    void sendMicLed(const Connection&, uint8_t, uint8_t) override { ++micLedCount; }
    void sendMicLedEndpoint(const SessionEndpoint&, uint8_t, uint8_t) override { ++micLedCount; }
    void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                          size_t) override {
        ++speakerCount;
    }
    void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                         size_t) override {
        ++hapticCount;
    }
    void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
};

class StubEncoder : public IAudioEncoder {
  public:
    size_t encode(const int16_t*, size_t, uint8_t* out, size_t outCap) override {
        if (outCap < 4) return 0;
        out[0] = 0xAA;
        out[1] = 0xBB;
        out[2] = 0xCC;
        out[3] = 0xDD;
        return 4;
    }
};

class StubCodecFactory : public IAudioCodecFactory {
  public:
    std::unique_ptr<IAudioDecoder> makeMicDecoder() override { return nullptr; }
    std::unique_ptr<IAudioEncoder> makeSpeakerEncoder() override {
        return std::make_unique<StubEncoder>();
    }
    std::unique_ptr<IAudioEncoder> makeHapticEncoder() override {
        return std::make_unique<StubEncoder>();
    }
};

void bindTestSlot(HotTable& hot, uint32_t token, uint32_t serial, uint32_t plugGen, uint16_t caps,
                  uint8_t ctrlIdx = 0) {
    HotSlot& slot = hot.slots[0];
    slot.token.store(token, std::memory_order_relaxed);
    slot.keyEpoch.store(1U, std::memory_order_relaxed);
    slot.session.store(hotSessionWord(1, true, true, true, true, true, true, true),
                       std::memory_order_relaxed);
    slot.ctrl[ctrlIdx].store(hotCtrlWord(true, serial), std::memory_order_relaxed);
    slot.padInfo[ctrlIdx].store(hotPadInfo(caps, CONTROLLER_TYPE_DUALSENSE, TOUCHPAD_MODE_DS4),
                                std::memory_order_relaxed);
    slot.padGen[ctrlIdx].store(plugGen, std::memory_order_relaxed);
    hot.padOwners[serial].store(hotPadOwner(0, ctrlIdx), std::memory_order_release);
    hot.publish(0, token);
}

void testSerialPool() {
    sess::SerialPool pool;
    NullLog log;
    check(pool.availableCount() == MAX_BACKEND_CONTROLLERS, "initial available count");

    const uint32_t s1 = pool.allocate();
    const uint32_t s2 = pool.allocate();
    check(s1 == 1U && s2 == 2U, "round-robin serial allocation");
    check(pool.isInUse(1U) && pool.isInUse(2U), "allocated serials marked in-use");

    pool.release(s1);
    check(!pool.isInUse(s1), "released serial no longer in-use");
    const uint32_t s3 = pool.allocate();
    check(s3 == 3U, "round-robin advances past just-released serial");

    pool.quarantine(s2, "vigem");
    check(pool.isQuarantined(s2) && !pool.isInUse(s2), "quarantined serial state");
    check(!pool.claim(s2), "cannot claim quarantined serial");

    // Wrong backend does not lift quarantine.
    check(pool.releaseSettled({SettledSerial{s2, "hidmaestro"}}, log) == 0U,
          "wrong backend cannot lift quarantine");
    check(pool.isQuarantined(s2), "quarantine preserved after wrong backend");

    // Matching backend lifts quarantine.
    check(pool.releaseSettled({SettledSerial{s2, "vigem"}}, log) == 1U,
          "matching backend lifts quarantine");
    check(!pool.isQuarantined(s2), "quarantine cleared");
    check(pool.claim(s2), "re-claiming settled serial succeeds");

    pool.markExternalActive(s2);
    check(pool.externalActiveCount() == 1 && pool.isExternal(s2), "external active tracking");
    pool.resetToExternalOnly();
    check(pool.isInUse(s2) && !pool.isInUse(s3), "resetToExternalOnly keeps external serials");
    check(pool.clearExternalActive(s2) && pool.externalActiveCount() == 0,
          "clearExternalActive decrements count");
}

void testTopologyPlanner() {
    StubGamepad backend;
    sess::SerialPool pool;
    Connection conn;
    conn.controllers[0].active = true;
    conn.controllers[0].serialNo = 1U;
    conn.controllers[0].identity = GamepadIdentity::Xbox;
    conn.controllers[0].controllerType = CONTROLLER_TYPE_XBOX;
    conn.controllers[0].caps = CAP_RUMBLE;
    check(pool.claim(1U), "claim slot 1 for existing pad");

    // Duplicate index deduplication keeps latest.
    ControllerDescriptor d0{};
    d0.ctrlIdx = 0;
    d0.type = CONTROLLER_TYPE_XBOX;
    d0.caps = CAP_RUMBLE;
    ControllerDescriptor d0Updated = d0;
    d0Updated.caps = CAP_RUMBLE | CAP_SPEAKER;
    ControllerDescriptor d1{};
    d1.ctrlIdx = 1;
    d1.type = CONTROLLER_TYPE_PLAYSTATION;
    d1.caps = CAP_RUMBLE | CAP_LIGHTBAR;
    const auto deduped = sess::dedupDescriptors({d0, d1, d0Updated});
    check(deduped.size() == 2U && (deduped[0].caps & CAP_SPEAKER) != 0,
          "dedupDescriptors replaces duplicate index");

    sess::TopologyChange change;
    std::vector<uint32_t> allocs;
    sess::planSessionPads(
        conn, deduped, backend, pool, [&](uint32_t s) { allocs.push_back(s); }, change);
    check(change.pads.size() == 2U, "two pad changes planned");
    check(change.pads[0].kind == sess::PadChange::Kind::Update && change.pads[0].addedSpeakerCap,
          "same-identity descriptor plans Update with addedSpeakerCap");
    check(change.pads[1].kind == sess::PadChange::Kind::Add && change.pads[1].serial == 2U,
          "inactive slot plans Add with fresh serial");
    check(allocs.size() == 1U && allocs[0] == 2U, "onSerialAllocated invoked for Add");

    // When pool is full, replug falls back to ReplugInPlace.
    while (pool.allocate() != 0U) {}
    sess::TopologyChange fullChange;
    ControllerDescriptor ds4At0{};
    ds4At0.ctrlIdx = 0;
    ds4At0.type = CONTROLLER_TYPE_PLAYSTATION;
    sess::planSessionPads(conn, {ds4At0}, backend, pool, {}, fullChange);
    check(fullChange.pads.size() == 1U &&
              fullChange.pads[0].kind == sess::PadChange::Kind::ReplugInPlace &&
              fullChange.pads[0].retiring == 1U && fullChange.pads[0].waits,
          "full pool triggers ReplugInPlace");
}

void testBackendFeedbackRouter() {
    HotTable hot;
    RxEpoch rx;
    StubClient client;
    const auto t0 = std::chrono::steady_clock::now();
    sess::BackendFeedbackRouter router(hot, rx, client, t0);

    const auto feedbackCaps = static_cast<uint16_t>(
        static_cast<unsigned>(CAP_RUMBLE) | static_cast<unsigned>(CAP_LIGHTBAR) |
        static_cast<unsigned>(CAP_TRIGGER_EFFECTS) | static_cast<unsigned>(CAP_PLAYER_LEDS) |
        static_cast<unsigned>(CAP_MIC));
    bindTestSlot(hot, 0x1234U, 1U, 7U, feedbackCaps);
    router.resetHotForSerial(1U, 7U);

    // Rumble forwarded and coalesced.
    RumbleReport r{1000, 2000, 0};
    router.handleRumbleFromBackend(1U, r);
    router.handleRumbleFromBackend(1U, r);
    check(client.rumbleCount == 1 && client.lastRumble.strongMagnitude == 1000,
          "rumble forwarded once and coalesced");

    // Lightbar forwarded and coalesced.
    router.handleLightbarFromBackend(1U, 10, 20, 30);
    router.handleLightbarFromBackend(1U, 10, 20, 30);
    check(client.lightbarCount == 1 && client.lastR == 10 && client.lastG == 20 &&
              client.lastB == 30,
          "lightbar forwarded once and coalesced");

    // Trigger effects seqlock update + coalesce.
    TriggerEffectsReport trig{};
    trig.right[0] = 0x02;
    router.handleTriggerEffectsFromBackend(1U, trig);
    router.handleTriggerEffectsFromBackend(1U, trig);
    check(client.triggerCount == 1, "trigger effects coalesced");

    // Player LEDs & Mic LED.
    router.handlePlayerLedsFromBackend(1U, 0x05);
    router.handlePlayerLedsFromBackend(1U, 0x05);
    check(client.playerLedsCount == 1, "player LEDs coalesced");

    router.handleMicLedFromBackend(1U, MIC_LED_STATE_ON);
    router.handleMicLedFromBackend(1U, MIC_LED_STATE_ON);
    router.handleMicLedFromBackend(1U, MIC_LED_STATE_COUNT); // malformed ignored
    check(client.micLedCount == 1, "mic LED coalesced and malformed rejected");

    // External feedback hook intercepts before HotTable routing.
    int extRumbles = 0;
    sess::ExternalGamepadFeedback ext{};
    ext.user = &extRumbles;
    ext.onRumble = [](void* u, uint32_t, const RumbleReport&) noexcept {
        ++(*static_cast<int*>(u));
    };
    router.installExternalFeedback(2U, &ext);
    router.handleRumbleFromBackend(2U, r);
    check(extRumbles == 1 && client.rumbleCount == 1, "external feedback hook intercepts rumble");
    router.detachExternalFeedback(2U);
}

void testOutboundAudioRouter() {
    HotTable hot;
    RxEpoch rx;
    StubClient client;
    StubGamepad backend;
    NullLog log;
    StubCodecFactory codecs;
    MicWorker mic(backend, log, hot, rx, &codecs);
    const auto t0 = std::chrono::steady_clock::now();
    sess::BackendFeedbackRouter feedback(hot, rx, client, t0);
    sess::OutboundAudioRouter audio(hot, rx, client, mic, &codecs, feedback);

    bindTestSlot(hot, 0x5678U, 1U, 3U, CAP_SPEAKER | CAP_RUMBLE);
    feedback.resetHotForSerial(1U, 3U);
    audio.stageCodecsForSerial(1U, false, true, false);

    // Silence suppressed, non-silence encoded & sent.
    std::vector<int16_t> silent(
        static_cast<size_t>(AUDIO_FRAME_SAMPLES) * static_cast<size_t>(AUDIO_SPEAKER_CHANNELS), 0);
    check(audio.handleSpeakerAudio(1U, silent.data(), AUDIO_FRAME_SAMPLES, true),
          "silent speaker frame accepted");
    check(audio.counts().speakerSilenceSuppressed == 1U && client.speakerCount == 0,
          "digital silence suppressed without TX");

    std::vector<int16_t> tone(static_cast<size_t>(AUDIO_FRAME_SAMPLES) *
                                  static_cast<size_t>(AUDIO_SPEAKER_CHANNELS),
                              12000);
    check(audio.handleSpeakerAudio(1U, tone.data(), AUDIO_FRAME_SAMPLES, true),
          "non-silent speaker frame accepted");
    check(audio.counts().speakerSent == 1U && client.speakerCount == 1,
          "non-silent speaker frame encoded & sent");

    // Policy off rejects.
    check(!audio.handleSpeakerAudio(1U, tone.data(), AUDIO_FRAME_SAMPLES, false),
          "speaker policy off blocks TX");

    // Haptic fallback to rumble when CAP_HAPTIC_AUDIO absent & CAP_RUMBLE present.
    check(audio.handleHapticAudio(1U, tone.data(), AUDIO_FRAME_SAMPLES, true),
          "haptic-to-rumble reduction accepted");
    check(audio.counts().hapticReducedToRumble == 1U && client.rumbleCount == 1,
          "haptic reduced to rumble and emitted");
}

void testHotInputDispatcher() {
    HotTable hot;
    RxEpoch rx;
    StubGamepad backend;
    StubClient client;
    NullLog log;
    PointerWorker pointer(backend, log, hot, &rx, &client, [] { return true; });
    MicWorker mic(backend, log, hot, rx, nullptr);
    const auto t0 = std::chrono::steady_clock::now();
    sess::BackendFeedbackRouter feedback(hot, rx, client, t0);
    sess::OutboundAudioRouter audio(hot, rx, client, mic, nullptr, feedback);
    std::atomic<int> activePads{1};
    sess::HotInputDispatcher dispatcher(hot, rx, backend, client, log, pointer, mic, audio,
                                        activePads);

    bindTestSlot(hot, 0x9999U, 1U, 5U, CAP_RUMBLE | CAP_MOTION);
    InputReport rep{};
    check(dispatcher.handleGamepadDataAndUpdate(0x9999U, 42U, 0x0100007FU, 5000U, 0U, rep, 0),
          "fused gamepad submit + datagram update succeeds");
    check(backend.inputCount == 1 && dispatcher.inputCountFor(1U) == 1U,
          "input submitted and counted");

    MotionReport mot{};
    mot.accelX = 100;
    check(dispatcher.handleMotionData(0x9999U, 0U, mot), "motion submitted");
    BatteryReport bat{85, BATTERY_STATUS_DISCHARGING};
    check(dispatcher.handleBatteryUpdate(0x9999U, 0U, bat), "battery accepted");
    BatteryReport badBat{150, BATTERY_STATUS_DISCHARGING};
    check(!dispatcher.handleBatteryUpdate(0x9999U, 0U, badBat), "malformed battery rejected");

    RxPadView view{};
    check(dispatcher.readRxPadForSnapshot(1U, view) && view.gen == 5U &&
              (view.flags & RX_PAD_MOTION) != 0 && (view.flags & RX_PAD_BATTERY) != 0 &&
              view.battery.level == 85,
          "RxPad snapshot reflects motion and battery");

    dispatcher.answerHeartbeat(0x9999U, nullptr, nullptr, nullptr);
    check(client.heartbeatCount == 1, "heartbeat ACK emitted");

    ClipboardMessage clip{};
    check(dispatcher.handleClipboardData(0x9999U, clip, true), "clipboard queued");
    int clipsDrained = 0;
    int modesDrained = 0;
    dispatcher.drainDeferredEvents([&](uint32_t, const ClipboardMessage&) { ++clipsDrained; },
                                   [&](uint32_t, const SessionModeMessage&) { ++modesDrained; });
    check(clipsDrained == 1 && modesDrained == 0, "deferred clipboard drained");
}

} // namespace

int main() {
    try {
        testSerialPool();
        testTopologyPlanner();
        testBackendFeedbackRouter();
        testOutboundAudioRouter();
        testHotInputDispatcher();
        std::cout << "test_session_collaborators: " << gPass << " passed, " << gFail << " failed\n";
        return gFail == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return 1;
    }
}
