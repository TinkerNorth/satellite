// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../src/net/inner_dispatch.h"
#include "../src/core/session_service.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "test_util.h"

// Bare port stubs; tests assert against the call counters to confirm whether a
// message was accepted or rejected.
struct StubGamepad : IGamepadPort {
    bool ensureBusOpen() override { return true; }
    void closeBus() override {}
    bool isBusOpen() const override { return busOpen; }
    bool pluginDevice(uint32_t, GamepadIdentity) override { return true; }
    bool supportsIdentity(GamepadIdentity) const override { return true; }
    bool unplugDevice(uint32_t) override { return true; }
    bool submitReport(uint32_t, const GamepadReport&) override {
        gamepadCalls++;
        return submitReturnVal;
    }
    void setRumbleCallback(RumbleCallback) override {}
    bool submitMotion(uint32_t, const MotionReport& r) override {
        motionCalls++;
        lastMotion = r;
        return false;
    }
    bool submitBattery(uint32_t, const BatteryReport& r) override {
        batteryCalls++;
        lastBattery = r;
        return false;
    }
    bool submitTouchpad(uint32_t, const TouchpadReport& r) override {
        touchpadCalls++;
        lastTouchpad = r;
        return false;
    }
    bool submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) override {
        relMouseCalls++;
        lastRelDx = dx;
        lastRelDy = dy;
        lastRelButtons = buttons;
        lastRelWheel = wheelV;
        return true;
    }
    bool supportsRelativeMouse() const override { return true; }
    void setLightbarCallback(const LightbarCallback&) override {}

    bool busOpen = true;
    bool submitReturnVal = true;
    int gamepadCalls = 0;
    int motionCalls = 0;
    int batteryCalls = 0;
    int touchpadCalls = 0;
    int relMouseCalls = 0;
    int lastRelDx = 0;
    int lastRelDy = 0;
    int lastRelWheel = 0;
    MouseButtons lastRelButtons{};
    MotionReport lastMotion{};
    BatteryReport lastBattery{};
    TouchpadReport lastTouchpad{};
};

// A session's-eye view of what dispatch handed the service. The mic path has no
// backend call to count (SAT-2 owns the decode), so the dispatch tests assert on
// the accept/drop log the service emits instead.
struct CountingLog : ILogPort {
    void logMsg(LogLevel, const std::string&, const std::string& msg) override {
        messages.push_back(msg);
    }
    int countContaining(const std::string& needle) const {
        int n = 0;
        for (const auto& m : messages) {
            if (m.find(needle) != std::string::npos) n++;
        }
        return n;
    }
    std::vector<std::string> messages;
};

struct StubClient : IClientPort {
    void updateClientAddr(uint32_t, const std::string&, uint16_t) override {}
    void removeClientAddr(uint32_t) override {}
    void sendHeartbeatAck(const SessionEndpoint&, bool, uint8_t, uint16_t, uint16_t) override {
        heartbeatAcks++;
    }
    void sendSessionClose(const Connection&, uint8_t) override {}
    void sendRumble(const Connection&, uint8_t, const RumbleReport&) override {}
    void sendLightbar(const Connection&, uint8_t, uint8_t, uint8_t, uint8_t) override {}
    void sendTriggerEffects(const Connection&, uint8_t, const TriggerEffectsReport&) override {}
    void sendPlayerLeds(const Connection&, uint8_t, uint8_t) override {}
    void sendSpeakerAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                          size_t) override {}
    void sendHapticAudio(const SessionEndpoint&, uint8_t, uint16_t, const uint8_t*,
                         size_t) override {}
    void sendMicLed(const Connection&, uint8_t, uint8_t) override {}
    void sendPointerRefused(const SessionEndpoint&, uint8_t) override {}
    int heartbeatAcks = 0;
};

struct StubLog : ILogPort {
    void logMsg(LogLevel, const std::string&, const std::string&) override {}
};

// Open a session with one active controller at index 0. Touchpad mode rides
// the descriptor (DS4 so dispatch tests see pass-through routing; the OFF
// default would drop every MSG_TOUCHPAD before a backend call is observable).
static uint32_t openWithController(SessionService& svc,
                                   const std::string& devId = "dev-receiver-test") {
    CryptoKey key = {};
    ControllerDescriptor d;
    d.ctrlIdx = 0;
    d.type = CONTROLLER_TYPE_XBOX;
    d.caps = 0;
    d.touchpadMode = TOUCHPAD_MODE_DS4;
    auto r = svc.upsertSession(devId, "ReceiverTest", "192.168.1.50", key, {d}, false);
    return r.token;
}

// Dispatch `msg` from an exact-size heap buffer with no slack, so an over-read
// past `payload + msgLen` runs off the allocation and ASan flags it in CI.
static DispatchResult dispatchTight(SessionService& svc, uint32_t token, uint16_t msgType,
                                    const std::vector<uint8_t>& msg) {
    std::vector<uint8_t> buf(msg);
    return dispatchInnerMessage(svc, token, msgType, buf.empty() ? nullptr : buf.data(),
                                static_cast<uint16_t>(buf.size()));
}

static void test_decodeMotionReport_littleEndian() {
    TEST("decodeMotionReport: decodes little-endian fields");
    // 16 wire bytes: gyroX..gyroZ, accelX..accelZ (6×i16 LE), then u32 LE.
    uint8_t p[MOTION_WIRE_PAYLOAD_BYTES] = {
        0x10, 0x20,            // gyroX  = 0x2010
        0xFF, 0xFF,            // gyroY  = -1
        0x00, 0x80,            // gyroZ  = -32768
        0x01, 0x00,            // accelX = 1
        0x00, 0x40,            // accelY = 0x4000
        0xFF, 0x7F,            // accelZ = 32767
        0x40, 0xE2, 0x01, 0x00 // timestampDeltaUs = 123456
    };
    MotionReport r = decodeMotionReport(p);
    EXPECT_EQ(static_cast<int>(r.gyroX), 0x2010);
    EXPECT_EQ(static_cast<int>(r.gyroY), -1);
    EXPECT_EQ(static_cast<int>(r.gyroZ), -32768);
    EXPECT_EQ(static_cast<int>(r.accelX), 1);
    EXPECT_EQ(static_cast<int>(r.accelY), 0x4000);
    EXPECT_EQ(static_cast<int>(r.accelZ), 32767);
    EXPECT_EQ(static_cast<unsigned long>(r.timestampDeltaUs), 123456UL);
}

static void test_decodeMotionReport_noOverRead() {
    TEST("decodeMotionReport: reads exactly MOTION_WIRE_PAYLOAD_BYTES, no more");
    std::vector<uint8_t> buf(MOTION_WIRE_PAYLOAD_BYTES, 0x5A);
    MotionReport r = decodeMotionReport(buf.data());
    // 0x5A5A = 23130 for every i16 field; u32 = 0x5A5A5A5A.
    EXPECT_EQ(static_cast<int>(r.gyroX), 0x5A5A);
    EXPECT_EQ(static_cast<unsigned long>(r.timestampDeltaUs), 0x5A5A5A5AUL);
}

static void test_decodeTouchpadReport_wireLayout() {
    TEST("decodeTouchpadReportV2: decodes fingers + buttons + eventTimeMs + scroll");
    uint8_t p[TOUCHPAD_WIRE_PAYLOAD_BYTES_V2] = {
        0x03,                   // fingerFlags: finger0 + finger1
        0x01,                   // buttons: left
        0x11,                   // finger0 trackingId
        0x34, 0x12,             // finger0 x = 0x1234
        0xFF, 0xFF,             // finger0 y = -1
        0x22,                   // finger1 trackingId
        0x00, 0x80,             // finger1 x = -32768
        0xFF, 0x7F,             // finger1 y = 32767
        0x78, 0x56, 0x34, 0x12, // eventTimeMs = 0x12345678 (LE)
        0x78, 0x00,             // scrollV = 120
    };
    TouchpadReport r = decodeTouchpadReportV2(p);
    EXPECT(r.finger0.active);
    EXPECT(r.finger1.active);
    EXPECT(r.buttonPressed);
    EXPECT(!r.rightPressed);
    EXPECT(!r.middlePressed);
    EXPECT_EQ(r.scrollV, (int16_t)120);
    EXPECT_EQ(static_cast<int>(r.finger0.trackingId), 0x11);
    EXPECT_EQ(static_cast<int>(r.finger0.x), 0x1234);
    EXPECT_EQ(static_cast<int>(r.finger0.y), -1);
    EXPECT_EQ(static_cast<int>(r.finger1.trackingId), 0x22);
    EXPECT_EQ(static_cast<int>(r.finger1.x), -32768);
    EXPECT_EQ(static_cast<int>(r.finger1.y), 32767);
    EXPECT_EQ(r.eventTimeMs, 0x12345678u);
}

static void test_decodeTouchpadReport_noOverRead() {
    TEST("decodeTouchpadReportV2: reads exactly TOUCHPAD_WIRE_PAYLOAD_BYTES_V2");
    std::vector<uint8_t> buf(TOUCHPAD_WIRE_PAYLOAD_BYTES_V2, 0x00);
    TouchpadReport r = decodeTouchpadReportV2(buf.data());
    EXPECT(!r.finger0.active);
    EXPECT(!r.finger1.active);
}

static void test_decodeAudioFrameHeader_bigEndianSeq() {
    TEST("decodeAudioFrameHeader: ctrlIdx then big-endian seq");
    // Unlike MOTION/TOUCHPAD (little-endian), the audio seq is BIG-endian:
    // it shares the shape of the other u16 BE fields on the feedback path.
    const uint8_t p[AUDIO_WIRE_HEADER_BYTES] = {0x07, 0x12, 0x34};
    AudioFrameHeader h = decodeAudioFrameHeader(p);
    EXPECT_EQ(static_cast<int>(h.ctrlIdx), 7);
    EXPECT_EQ(static_cast<int>(h.seq), 0x1234);

    const uint8_t zero[AUDIO_WIRE_HEADER_BYTES] = {0x00, 0x00, 0x00};
    EXPECT_EQ(static_cast<int>(decodeAudioFrameHeader(zero).seq), 0);
    // Wrap boundary: the receiver's gap logic keys on this value wrapping.
    const uint8_t top[AUDIO_WIRE_HEADER_BYTES] = {0xFF, 0xFF, 0xFF};
    EXPECT_EQ(static_cast<int>(decodeAudioFrameHeader(top).ctrlIdx), 0xFF);
    EXPECT_EQ(static_cast<int>(decodeAudioFrameHeader(top).seq), 0xFFFF);
}

static void test_encodeAudioFrameHeader_byteExactAndRoundTrip() {
    TEST("encodeAudioFrameHeader: byte-exact, and decode is its inverse");
    uint8_t p[AUDIO_WIRE_HEADER_BYTES] = {0xAA, 0xAA, 0xAA};
    encodeAudioFrameHeader(p, 3, 0xBEEF);
    EXPECT_EQ(static_cast<int>(p[0]), 3);
    EXPECT_EQ(static_cast<int>(p[1]), 0xBE); // high byte first
    EXPECT_EQ(static_cast<int>(p[2]), 0xEF);

    // Round-trip every interesting seq: zero, both single-byte halves, the
    // wrap boundary, and the value after it.
    for (uint32_t seq : {0u, 1u, 0x00FFu, 0x0100u, 0xFF00u, 0xFFFEu, 0xFFFFu}) {
        encodeAudioFrameHeader(p, 12, static_cast<uint16_t>(seq));
        AudioFrameHeader h = decodeAudioFrameHeader(p);
        EXPECT_EQ(static_cast<int>(h.ctrlIdx), 12);
        EXPECT_EQ(static_cast<unsigned long>(h.seq), static_cast<unsigned long>(seq));
    }
}

// Exactness is the whole safety argument for suppressing these frames: a
// threshold would eventually swallow something a player could hear, and the
// speaker path has no way to tell quiet game audio from an idle endpoint.
static void test_isDigitalSilence() {
    TEST("isDigitalSilence: all-zero is silence, any non-zero sample is not");
    std::vector<int16_t> zeros(static_cast<size_t>(AUDIO_FRAME_SAMPLES) * AUDIO_SPEAKER_CHANNELS,
                               0);
    EXPECT(isDigitalSilence(zeros.data(), zeros.size()));

    for (size_t at : {(size_t)0, zeros.size() / 2, zeros.size() - 1}) {
        std::vector<int16_t> one = zeros;
        one[at] = 1;
        EXPECT(!isDigitalSilence(one.data(), one.size()));
        one[at] = -1;
        EXPECT(!isDigitalSilence(one.data(), one.size()));
    }

    TEST("isDigitalSilence: the quietest audible sample is not silence");
    std::vector<int16_t> lsb(zeros.size(), 0);
    lsb[7] = 1;
    EXPECT(!isDigitalSilence(lsb.data(), lsb.size()));

    TEST("isDigitalSilence: a full-scale frame is not silence");
    std::vector<int16_t> loud(zeros.size(), 32767);
    EXPECT(!isDigitalSilence(loud.data(), loud.size()));
    std::vector<int16_t> loudNeg(zeros.size(), -32768);
    EXPECT(!isDigitalSilence(loudNeg.data(), loudNeg.size()));

    TEST("isDigitalSilence: null is not silence, and an empty span is");
    EXPECT(!isDigitalSilence(nullptr, 0));
    EXPECT(!isDigitalSilence(nullptr, 16));
    EXPECT(isDigitalSilence(zeros.data(), 0));

    TEST("isDigitalSilence: it only reads the samples it was given");
    std::vector<int16_t> tail(zeros.size(), 0);
    tail.back() = 999;
    EXPECT(isDigitalSilence(tail.data(), tail.size() - 1));
    EXPECT(!isDigitalSilence(tail.data(), tail.size()));
}

static void test_micAudioWireConstants() {
    TEST("mic/speaker audio wire constants match the contract");
    EXPECT_EQ((int)MSG_MIC_AUDIO, 0x0012);
    EXPECT_EQ((int)MSG_SPEAKER_AUDIO, 0x0013);
    EXPECT_EQ((int)MSG_MIC_LED, 0x0014);
    EXPECT_EQ(AUDIO_WIRE_HEADER_BYTES, 3);      // ctrlIdx(1) + seq(2)
    EXPECT_EQ(AUDIO_WIRE_MIN_PAYLOAD_BYTES, 4); // + one Opus byte
    EXPECT_EQ(AUDIO_SAMPLE_RATE_HZ, 48000);
    EXPECT_EQ(AUDIO_FRAME_MS, 20);
    EXPECT_EQ(AUDIO_FRAME_SAMPLES, 960);
    EXPECT_EQ(AUDIO_MIC_CHANNELS, 1);
    EXPECT_EQ(AUDIO_SPEAKER_CHANNELS, 2);
    EXPECT_EQ(MIC_AUDIO_MAX_PACKETS_PER_SEC, 75);
    EXPECT_EQ((int)MIC_LED_STATE_OFF, 0);
    EXPECT_EQ((int)MIC_LED_STATE_ON, 1);
    EXPECT_EQ((int)MIC_LED_STATE_PULSE, 2);
    EXPECT_EQ((int)MIC_LED_STATE_COUNT, 3);
    // The datagram ceiling both buffers are sized from, and its two derived
    // inner limits (header 8 + tag 16 of overhead, then the 4-byte inner header).
    EXPECT_EQ(UDP_DATAGRAM_MAX_BYTES, 1500);
    EXPECT_EQ(MAX_INNER_MESSAGE_BYTES, 1476);
    EXPECT_EQ(MAX_INNER_PAYLOAD_BYTES, 1472);
}

// Open a session whose slot 0 advertises CAP_MIC, so mic frames clear the cap
// gate and the rate limiter becomes the observable.
static uint32_t openWithMicController(SessionService& svc,
                                      const std::string& devId = "dev-mic-test") {
    CryptoKey key = {};
    ControllerDescriptor d;
    d.ctrlIdx = 0;
    d.type = CONTROLLER_TYPE_DUALSENSE;
    d.caps = CAP_MIC;
    d.touchpadMode = TOUCHPAD_MODE_OFF;
    auto r = svc.upsertSession(devId, "MicTest", "192.168.1.51", key, {d}, false);
    return r.token;
}

// A well-formed MSG_MIC_AUDIO frame: ctrlIdx + seq + `opusBytes` filler.
static std::vector<uint8_t> micFrame(uint8_t ctrlIdx, uint16_t seq, size_t opusBytes) {
    std::vector<uint8_t> msg(AUDIO_WIRE_HEADER_BYTES + opusBytes, 0x5A);
    encodeAudioFrameHeader(msg.data(), ctrlIdx, seq);
    return msg;
}

static void test_dispatch_micAudio_truncatedRejected() {
    TEST("dispatchInnerMessage: truncated MSG_MIC_AUDIO never reaches the service");
    StubGamepad gp;
    StubClient cl;
    CountingLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc); // caps = 0, so any arrival logs once

    // Header-only and shorter: 0..3 bytes all lack an Opus byte. None may reach
    // the service, so none may produce the once-per-session drop line.
    for (int len = 0; len < AUDIO_WIRE_MIN_PAYLOAD_BYTES; ++len) {
        std::vector<uint8_t> msg(static_cast<size_t>(len), 0x5A);
        dispatchTight(svc, token, MSG_MIC_AUDIO, msg);
    }
    EXPECT_EQ(lg.countContaining("Mic audio"), 0);

    // One more byte is the smallest legal frame (a 1-byte Opus DTX packet) and
    // must get through the guard to the service's cap gate.
    dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(0, 1, 1));
    EXPECT_EQ(lg.countContaining("never advertised the mic cap"), 1);
}

static void test_dispatch_micAudio_reachesServiceAndRateLimits() {
    TEST("dispatchInnerMessage: MSG_MIC_AUDIO reaches the service until the rate limit");
    StubGamepad gp;
    StubClient cl;
    CountingLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithMicController(svc);

    // MIC_AUDIO_MAX_PACKETS_PER_SEC frames all clear every gate; the window is
    // a whole second, so a test loop cannot outrun it.
    for (int i = 0; i < MIC_AUDIO_MAX_PACKETS_PER_SEC; ++i) {
        dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(0, (uint16_t)i, 40));
    }
    EXPECT_EQ(lg.countContaining("Mic audio"), 0);

    // The next one is over the ceiling: dropped, logged exactly once however
    // many more arrive.
    dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(0, 999, 40));
    dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(0, 1000, 40));
    EXPECT_EQ(lg.countContaining("packets/s"), 1);
}

static void test_dispatch_micAudio_unknownSlotAndToken() {
    TEST("dispatchInnerMessage: MSG_MIC_AUDIO for an unbound slot or token is dropped");
    StubGamepad gp;
    StubClient cl;
    CountingLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithMicController(svc);

    // Slot 5 is not bound; slot 255 is past MAX_CONTROLLERS_PER_CONN entirely.
    dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(5, 0, 20));
    dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(255, 0, 20));
    EXPECT_EQ(lg.countContaining("no such bound controller"), 1); // once per session

    // An unknown token has no session to log against and must stay silent.
    dispatchTight(svc, token ^ 0xFFFFFFFFu, MSG_MIC_AUDIO, micFrame(0, 0, 20));
    EXPECT_EQ(lg.countContaining("Mic audio"), 1); // still just the slot line
}

static void test_dispatch_handledFlagSplitsMalformedFromUnknown() {
    TEST("dispatchInnerMessage: a well-formed frame of every dispatched type reports handled");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    EXPECT(dispatchTight(svc, token, MSG_HEARTBEAT_PING, {}).handled);
    EXPECT(dispatchTight(svc, token, MSG_GAMEPAD_DATA, std::vector<uint8_t>(13, 0)).handled);
    EXPECT(dispatchTight(svc, token, MSG_MOTION,
                         std::vector<uint8_t>(1 + MOTION_WIRE_PAYLOAD_BYTES, 0))
               .handled);
    EXPECT(dispatchTight(svc, token, MSG_BATTERY, std::vector<uint8_t>(3, 0)).handled);
    EXPECT(dispatchTight(svc, token, MSG_TOUCHPAD,
                         std::vector<uint8_t>(1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V1, 0))
               .handled);
    EXPECT(dispatchTight(svc, token, MSG_POINTER,
                         std::vector<uint8_t>(TOUCHPAD_WIRE_PAYLOAD_BYTES_V2, 0))
               .handled);

    TEST("dispatchInnerMessage: handled means parsed and delivered, not accepted by policy");
    // The slot advertised no CAP_MIC, so the service drops the frame -- but the
    // frame itself was well formed, which is the distinction the caller counts.
    EXPECT(dispatchTight(svc, token, MSG_MIC_AUDIO, micFrame(0, 1, 8)).handled);

    TEST("dispatchInnerMessage: every length-guard rejection reports not handled");
    EXPECT(!dispatchTight(svc, token, MSG_GAMEPAD_DATA, std::vector<uint8_t>(12, 0)).handled);
    EXPECT(
        !dispatchTight(svc, token, MSG_MOTION, std::vector<uint8_t>(MOTION_WIRE_PAYLOAD_BYTES, 0))
             .handled);
    EXPECT(!dispatchTight(svc, token, MSG_BATTERY, std::vector<uint8_t>(2, 0)).handled);
    EXPECT(!dispatchTight(svc, token, MSG_TOUCHPAD,
                          std::vector<uint8_t>(TOUCHPAD_WIRE_PAYLOAD_BYTES_V1, 0))
                .handled);
    for (int len = 0; len < TOUCHPAD_WIRE_PAYLOAD_BYTES_V2; ++len) {
        EXPECT(
            !dispatchTight(svc, token, MSG_POINTER, std::vector<uint8_t>((size_t)len, 0)).handled);
    }
    for (int len = 0; len < AUDIO_WIRE_MIN_PAYLOAD_BYTES; ++len) {
        EXPECT(!dispatchTight(svc, token, MSG_MIC_AUDIO, std::vector<uint8_t>((size_t)len, 0))
                    .handled);
    }

    TEST("dispatchInnerMessage: unknown and deleted opcodes report not handled");
    for (uint16_t t : {(uint16_t)0x0004, (uint16_t)0x0005, (uint16_t)0x0008, (uint16_t)0x000E,
                       (uint16_t)0x7FFF}) {
        EXPECT(!dispatchTight(svc, token, t, std::vector<uint8_t>(40, 0)).handled);
    }
}

static void test_dispatch_motion_truncatedRejected() {
    TEST("dispatchInnerMessage: truncated MSG_MOTION is rejected (no decode)");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    // A full MSG_MOTION payload is 1 + MOTION_WIRE_PAYLOAD_BYTES = 17 bytes.
    // Every length 0..16 must be rejected before decodeMotionReport runs.
    for (int len = 0; len < 1 + MOTION_WIRE_PAYLOAD_BYTES; ++len) {
        std::vector<uint8_t> msg(static_cast<size_t>(len), 0x5A);
        dispatchTight(svc, token, MSG_MOTION, msg);
    }
    EXPECT_EQ(gp.motionCalls, 0); // nothing decoded / forwarded
}

static void test_dispatch_motion_exactLengthAccepted() {
    TEST("dispatchInnerMessage: MSG_MOTION at exact wire length is decoded");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> msg(1 + MOTION_WIRE_PAYLOAD_BYTES, 0x00);
    msg[0] = 0; // ctrlIdx
    msg[1] = 0x39;
    msg[2] = 0x30; // gyroX = 0x3039 = 12345
    dispatchTight(svc, token, MSG_MOTION, msg);
    EXPECT_EQ(gp.motionCalls, 1);
    EXPECT_EQ(static_cast<int>(gp.lastMotion.gyroX), 12345);
}

static void test_dispatch_motion_oversizedAccepted() {
    TEST("dispatchInnerMessage: oversized MSG_MOTION decodes only the leading bytes");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    // 8 trailing junk bytes past the 17-byte payload, a forward-compatible
    // sender extension. The guard is `>=`, so it is accepted; the decoder
    // still reads only the documented 16 bytes after ctrlIdx.
    std::vector<uint8_t> msg(1 + MOTION_WIRE_PAYLOAD_BYTES + 8, 0x00);
    msg[0] = 0;
    msg[3] = 0x01; // gyroY low byte → gyroY = 1
    dispatchTight(svc, token, MSG_MOTION, msg);
    EXPECT_EQ(gp.motionCalls, 1);
    EXPECT_EQ(static_cast<int>(gp.lastMotion.gyroY), 1);
}

static void test_dispatch_battery_truncatedRejected() {
    TEST("dispatchInnerMessage: truncated MSG_BATTERY is rejected");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    // Full payload is ctrlIdx(1) + level(1) + status(1) = 3 bytes.
    for (int len = 0; len < 3; ++len) {
        std::vector<uint8_t> msg(static_cast<size_t>(len), 0x01);
        dispatchTight(svc, token, MSG_BATTERY, msg);
    }
    EXPECT_EQ(gp.batteryCalls, 0);
}

static void test_dispatch_battery_exactLengthAccepted() {
    TEST("dispatchInnerMessage: MSG_BATTERY at exact wire length is decoded");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> msg = {/*ctrlIdx*/ 0, /*level*/ 75, /*status*/ BATTERY_STATUS_CHARGING};
    dispatchTight(svc, token, MSG_BATTERY, msg);
    EXPECT_EQ(gp.batteryCalls, 1);
    EXPECT_EQ(static_cast<int>(gp.lastBattery.level), 75);
    EXPECT_EQ(static_cast<int>(gp.lastBattery.status), static_cast<int>(BATTERY_STATUS_CHARGING));
}

static void test_dispatch_touchpad_truncatedRejected() {
    TEST("dispatchInnerMessage: truncated MSG_TOUCHPAD is rejected (no decode)");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    // The smallest valid frame is the v1 one: 1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V1 = 16 bytes.
    for (int len = 0; len < 1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V1; ++len) {
        std::vector<uint8_t> msg(static_cast<size_t>(len), 0x07);
        dispatchTight(svc, token, MSG_TOUCHPAD, msg);
    }
    EXPECT_EQ(gp.touchpadCalls, 0);
}

static void test_dispatch_touchpad_exactLengthAccepted() {
    TEST("dispatchInnerMessage: both touchpad frame generations decode by length");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> v2(1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V2, 0x00);
    v2[0] = 0;    // ctrlIdx
    v2[1] = 0x01; // fingerFlags: finger0 active
    v2[3] = 0x2A; // finger0 trackingId
    dispatchTight(svc, token, MSG_TOUCHPAD, v2);
    EXPECT_EQ(gp.touchpadCalls, 1);
    EXPECT(gp.lastTouchpad.finger0.active);
    EXPECT_EQ(static_cast<int>(gp.lastTouchpad.finger0.trackingId), 0x2A);

    std::vector<uint8_t> v1(1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V1, 0x00);
    v1[0] = 0;    // ctrlIdx
    v1[1] = 0x05; // flags: finger0 active + button pressed
    v1[2] = 0x33; // finger0 trackingId
    dispatchTight(svc, token, MSG_TOUCHPAD, v1);
    EXPECT_EQ(gp.touchpadCalls, 2);
    EXPECT(gp.lastTouchpad.finger0.active);
    EXPECT(gp.lastTouchpad.buttonPressed);
    EXPECT_EQ(static_cast<int>(gp.lastTouchpad.finger0.trackingId), 0x33);
}

static void test_dispatch_pointer_v5_zeroPadSession() {
    TEST("dispatchInnerMessage: MSG_POINTER (0x0016) works with 0 bound controllers and rejects "
         "truncated frames");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    CryptoKey key = {};
    const auto opened = svc.upsertSession("dev-v5-ptr", "V5Mouse", "192.168.1.60", key, {},
                                          /*requestMouseControl=*/true, PROTOCOL_VERSION);
    EXPECT(opened.ok);
    EXPECT(opened.mouseControlGranted);

    // 0..17 bytes are rejected before decode.
    for (int len = 0; len < TOUCHPAD_WIRE_PAYLOAD_BYTES_V2; ++len) {
        EXPECT(!dispatchTight(svc, opened.token, MSG_POINTER,
                              std::vector<uint8_t>(static_cast<size_t>(len), 0x01))
                    .handled);
    }
    svc.drainPointerForTest();
    EXPECT_EQ(gp.relMouseCalls, 0);

    // Exact 18-byte v2 payload (no leading ctrlIdx): left button + wheel = 120.
    std::vector<uint8_t> pkt(TOUCHPAD_WIRE_PAYLOAD_BYTES_V2, 0x00);
    pkt[0] = 0x01; // finger0 active
    pkt[1] = 0x01; // buttons: left
    pkt[2] = 0x07; // trackingId
    pkt[12] = 0xE8;
    pkt[13] = 0x03; // eventTimeMs = 1000
    pkt[16] = 0x78; // scrollV = 120 (LE)
    pkt[17] = 0x00;
    EXPECT(dispatchTight(svc, opened.token, MSG_POINTER, pkt).handled);
    EXPECT(svc.drainPointerForTest());
    EXPECT_EQ(gp.relMouseCalls, 1);
    EXPECT(gp.lastRelButtons.left);
    EXPECT_EQ(gp.lastRelWheel, 120);
}

static void test_dispatch_heartbeatReadByLength() {
    TEST("dispatchInnerMessage: HEARTBEAT is read by length, and any length is a heartbeat");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    struct Notices : IScreenNoticePort {
        std::vector<uint32_t> sent;
        void sendScreenState(const SessionEndpoint&, uint32_t epoch) override {
            sent.push_back(epoch);
        }
    } notices;
    const satellite::screen::ScreenEpoch epoch(0x01020304u);
    svc.setScreenHost({[] { return HostMediaSupport{true, true, true, true}; }, [] { return true; },
                       &epoch, &notices});
    CryptoKey key = {};
    const auto opened = svc.upsertSession("dev-v6", "Viewer", "192.168.1.61", key, {}, false,
                                          PROTOCOL_VERSION, /*requestScreen=*/true);
    EXPECT(opened.screen.granted);
    for (int len = 0; len < HEARTBEAT_SCREEN_EPOCH_BYTES; ++len) {
        const DispatchResult dr =
            dispatchTight(svc, opened.token, MSG_HEARTBEAT_PING,
                          std::vector<uint8_t>(static_cast<size_t>(len), 0xFF));
        EXPECT(dr.handled);
        EXPECT(!dr.carriedScreenEpoch);
    }
    EXPECT(notices.sent.empty());
    DispatchResult dr = dispatchTight(svc, opened.token, MSG_HEARTBEAT_PING, {1, 2, 3, 4});
    EXPECT(dr.handled && dr.carriedScreenEpoch);
    EXPECT(notices.sent.empty());
    dr = dispatchTight(svc, opened.token, MSG_HEARTBEAT_PING, {0, 0, 0, 0});
    EXPECT(dr.handled && dr.carriedScreenEpoch);
    EXPECT(notices.sent == std::vector<uint32_t>{0x01020304u});
}

static void test_dispatch_gamepad_truncatedRejected() {
    TEST("dispatchInnerMessage: truncated MSG_GAMEPAD_DATA is rejected");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    // Full payload is ctrlIdx(1) + GamepadReport(12) = 13 bytes.
    for (int len = 0; len < 13; ++len) {
        std::vector<uint8_t> msg(static_cast<size_t>(len), 0x00);
        DispatchResult dr = dispatchTight(svc, token, MSG_GAMEPAD_DATA, msg);
        EXPECT(!dr.wasGamepadData); // guard tripped before the report was read
    }
    EXPECT_EQ(gp.gamepadCalls, 0);
}

static void test_dispatch_gamepad_exactLengthAccepted() {
    TEST("dispatchInnerMessage: MSG_GAMEPAD_DATA at exact wire length is forwarded");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> msg(13, 0x00); // ctrlIdx + 12-byte report
    DispatchResult dr = dispatchTight(svc, token, MSG_GAMEPAD_DATA, msg);
    EXPECT(dr.wasGamepadData);
    EXPECT(dr.gamepadOk);
    EXPECT_EQ(gp.gamepadCalls, 1);
}

static void test_dispatch_unknownTypeIgnored() {
    TEST("dispatchInnerMessage: unknown message type is ignored, no decode");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> msg(40, 0xFF); // arbitrary bytes
    DispatchResult dr = dispatchTight(svc, token, /*msgType=*/0x7FFF, msg);
    EXPECT(!dr.wasGamepadData);
    EXPECT_EQ(gp.motionCalls, 0);
    EXPECT_EQ(gp.batteryCalls, 0);
    EXPECT_EQ(gp.touchpadCalls, 0);
}

static void test_dispatch_heartbeatZeroLength() {
    TEST("dispatchInnerMessage: MSG_HEARTBEAT_PING with empty payload is handled");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> empty;
    dispatchTight(svc, token, MSG_HEARTBEAT_PING, empty);
    EXPECT_EQ(cl.heartbeatAcks, 1);
}

// Topology mutation is REST-only: the deleted registration opcodes (0x0004
// ADD, 0x0005 REMOVE, 0x0008 TYPE, 0x000E CAPS_UPDATE) MUST fall through to
// the default drop; a spoofed or stale datagram can never mutate the
// controller set again.
static void test_dispatch_deletedRegistrationOpcodesAreDropped() {
    TEST("dispatchInnerMessage: deleted registration opcodes mutate nothing");
    StubGamepad gp;
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    auto countActive = [&] {
        return (int)svc.getConnectionsSnapshot().connections[0].controllers.size();
    };
    auto typeOfSlot0 = [&] {
        return svc.getConnectionsSnapshot().connections[0].controllers[0].controllerType;
    };
    EXPECT_EQ(countActive(), 1);

    // 0x0004 ADD (idx 1, caps, type): must not plug a second pad.
    std::vector<uint8_t> add = {0x01, 0x00, 0x00, CONTROLLER_TYPE_PLAYSTATION};
    dispatchTight(svc, token, 0x0004, add);
    EXPECT_EQ(countActive(), 1);

    // 0x0005 REMOVE (idx 0): must not unplug the live pad.
    std::vector<uint8_t> remove = {0x00};
    dispatchTight(svc, token, 0x0005, remove);
    EXPECT_EQ(countActive(), 1);

    // 0x0008 TYPE (idx 0 -> PlayStation): must not switch the family.
    std::vector<uint8_t> type = {0x00, CONTROLLER_TYPE_PLAYSTATION};
    dispatchTight(svc, token, 0x0008, type);
    EXPECT_EQ((int)typeOfSlot0(), (int)CONTROLLER_TYPE_XBOX);

    // 0x000E CAPS_UPDATE (idx 0, CAP_MOTION): must not rewrite caps.
    const uint16_t caps = CAP_MOTION;
    std::vector<uint8_t> capsMsg = {0x00, (uint8_t)(caps >> 8U), (uint8_t)(caps & 0xFFU)};
    dispatchTight(svc, token, 0x000E, capsMsg);
    EXPECT(!svc.getConnectionsSnapshot().connections[0].controllers[0].motionCapable);

    // 0x0007 SERVER_STATUS arriving inbound (it was downstream-only anyway).
    std::vector<uint8_t> status = {0x01, 0x02};
    dispatchTight(svc, token, 0x0007, status);
    EXPECT_EQ(countActive(), 1);
}

static void test_dispatch_gamepad_backendRejectReportsNotOk() {
    TEST("dispatchInnerMessage: MSG_GAMEPAD_DATA surfaces a backend reject as gamepadOk=false");
    StubGamepad gp;
    gp.submitReturnVal = false; // backend refuses the submit
    StubClient cl;
    StubLog lg;
    SessionService svc(gp, cl, lg);
    uint32_t token = openWithController(svc);

    std::vector<uint8_t> msg(13, 0); // ctrlIdx + 12-byte report
    DispatchResult dr = dispatchTight(svc, token, MSG_GAMEPAD_DATA, msg);
    EXPECT(dr.wasGamepadData);
    EXPECT(!dr.gamepadOk);
    EXPECT_EQ(gp.gamepadCalls, 1);
}

static void test_parseInnerHeader() {
    TEST("parseInnerHeader: type and length are big-endian, and the length must fit");
    const uint8_t frame[] = {0x12, 0x34, 0x00, 0x02, 0xAA, 0xBB};
    InnerHeader h;
    EXPECT(parseInnerHeader(frame, sizeof(frame), h));
    EXPECT_EQ(h.msgType, 0x1234);
    EXPECT_EQ(h.msgLen, 2);

    TEST("parseInnerHeader: a length that runs past the plaintext is malformed");
    EXPECT(!parseInnerHeader(frame, 5, h));

    TEST("parseInnerHeader: a zero-length payload at exactly the header is well-formed");
    const uint8_t bare[] = {0x00, 0x01, 0x00, 0x00};
    EXPECT(parseInnerHeader(bare, sizeof(bare), h));
    EXPECT_EQ(h.msgType, 1);
    EXPECT_EQ(h.msgLen, 0);

    TEST("parseInnerHeader: fewer than four bytes cannot hold a header");
    for (size_t n = 0; n < 4; n++) EXPECT(!parseInnerHeader(frame, n, h));
}

int main() {
    return satellite::test::runMain("test_receiver", [] {
        std::cout << "Running receiver wire-decode tests...\n\n";

        test_decodeMotionReport_littleEndian();
        test_decodeMotionReport_noOverRead();
        test_decodeTouchpadReport_wireLayout();
        test_decodeTouchpadReport_noOverRead();
        test_decodeAudioFrameHeader_bigEndianSeq();
        test_encodeAudioFrameHeader_byteExactAndRoundTrip();
        test_isDigitalSilence();
        test_micAudioWireConstants();
        test_parseInnerHeader();

        test_dispatch_handledFlagSplitsMalformedFromUnknown();
        test_dispatch_micAudio_truncatedRejected();
        test_dispatch_micAudio_reachesServiceAndRateLimits();
        test_dispatch_micAudio_unknownSlotAndToken();

        test_dispatch_motion_truncatedRejected();
        test_dispatch_motion_exactLengthAccepted();
        test_dispatch_motion_oversizedAccepted();

        test_dispatch_battery_truncatedRejected();
        test_dispatch_battery_exactLengthAccepted();

        test_dispatch_touchpad_truncatedRejected();
        test_dispatch_touchpad_exactLengthAccepted();
        test_dispatch_pointer_v5_zeroPadSession();

        test_dispatch_heartbeatReadByLength();
        test_dispatch_gamepad_truncatedRejected();
        test_dispatch_gamepad_exactLengthAccepted();

        test_dispatch_unknownTypeIgnored();
        test_dispatch_heartbeatZeroLength();

        test_dispatch_deletedRegistrationOpcodesAreDropped();
        test_dispatch_gamepad_backendRejectReportsNotOk();
    });
}
