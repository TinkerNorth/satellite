// SPDX-License-Identifier: LGPL-3.0-or-later

#include "../src/core/wire_stats.h"
#include "../src/core/wire_message.h"

#include <iostream>
#include <string>

#include "test_util.h"

using satellite::classifyInbound;
using satellite::classifyOutbound;
using satellite::InboundMessage;
using satellite::OutboundMessage;
using satellite::WireCounts;
using satellite::WireStats;

static uint64_t totalOf(WireStats& w) {
    uint64_t sum = 0;
    w.forEachCounter([&sum](std::atomic<uint64_t>& c) { sum += c.load(); });
    return sum;
}

static int counterCount(WireStats& w) {
    int n = 0;
    w.forEachCounter([&n](std::atomic<uint64_t>&) { n++; });
    return n;
}

static void test_resetCoversEveryCounter() {
    TEST("reset() zeroes every counter the struct declares");
    WireStats w;
    w.forEachCounter([](std::atomic<uint64_t>& c) { c.store(7); });
    const int fields = counterCount(w);
    EXPECT(fields > 0);
    EXPECT_EQ(totalOf(w), (uint64_t)(7 * fields));
    w.reset();
    EXPECT_EQ(totalOf(w), (uint64_t)0);

    TEST("reset() also forgets the last unknown-token sender");
    w.rxUnknownTokenSender.store(0x1701A8C0u);
    w.reset();
    EXPECT_EQ(w.rxUnknownTokenSender.load(), (uint32_t)0);
}

struct TypeSlot {
    uint16_t type;
    const char* name;
    std::atomic<uint64_t> WireStats::* slot;
};

static void test_inboundTypeMapping() {
    const TypeSlot cases[] = {
        {MSG_HEARTBEAT_PING, "heartbeat", &WireStats::rxHeartbeat},
        {MSG_MOTION, "motion", &WireStats::rxMotion},
        {MSG_BATTERY, "battery", &WireStats::rxBattery},
        {MSG_TOUCHPAD, "pointer", &WireStats::rxPointer},
        {MSG_POINTER, "sessionPointer", &WireStats::rxPointer},
        {MSG_MIC_AUDIO, "micAudio", &WireStats::rxMicAudio},
    };
    for (const auto& c : cases) {
        TEST(std::string("recordInbound: an accepted ") + c.name + " lands in exactly one slot");
        WireStats w;
        w.recordInbound(c.type, true);
        EXPECT_EQ((w.*(c.slot)).load(), (uint64_t)1);
        EXPECT_EQ(totalOf(w), (uint64_t)1);
    }
}

static void test_screenHeartbeatCountsBesideTheHeartbeat() {
    TEST("recordScreenHeartbeat: its own slot, carried into the snapshot");
    WireStats w;
    w.recordInbound(MSG_HEARTBEAT_PING, true);
    w.recordScreenHeartbeat();
    w.recordInbound(MSG_HEARTBEAT_PING, true);
    EXPECT_EQ(w.snapshot().rx.heartbeat, (uint64_t)2);
    EXPECT_EQ(w.snapshot().rx.screenHeartbeat, (uint64_t)1);
    EXPECT_EQ(totalOf(w), (uint64_t)3);
}

static void test_inboundGamepadIsLeftToTheHotPath() {
    TEST("recordInbound: accepted input frames move nothing (submitOk/submitFail own them)");
    WireStats w;
    w.recordInbound(MSG_GAMEPAD_DATA, true);
    EXPECT_EQ(totalOf(w), (uint64_t)0);
}

static void test_inboundRejectionSplit() {
    TEST("recordInbound: a known opcode that failed its length guard is malformed");
    const uint16_t known[] = {MSG_GAMEPAD_DATA, MSG_HEARTBEAT_PING, MSG_MOTION,   MSG_BATTERY,
                              MSG_TOUCHPAD,     MSG_POINTER,        MSG_MIC_AUDIO};
    for (uint16_t t : known) {
        WireStats w;
        w.recordInbound(t, false);
        EXPECT_EQ(w.rxMalformed.load(), (uint64_t)1);
        EXPECT_EQ(totalOf(w), (uint64_t)1);
    }

    TEST("recordInbound: an unrecognised opcode is not malformed");
    const uint16_t unknown[] = {0x0000, 0x0004, 0x0005, 0x0008, 0x000E, 0x0099, 0x7FFF, 0xFFFF};
    for (uint16_t t : unknown) {
        WireStats w;
        w.recordInbound(t, false);
        EXPECT_EQ(w.rxUnknownType.load(), (uint64_t)1);
        EXPECT_EQ(w.rxMalformed.load(), (uint64_t)0);
        EXPECT_EQ(totalOf(w), (uint64_t)1);
    }

    TEST("recordInbound: the deleted registration opcodes stay unknown, never malformed");
    EXPECT(classifyInbound(0x0004) == InboundMessage::Unknown);
    EXPECT(classifyInbound(0x0005) == InboundMessage::Unknown);
    EXPECT(classifyInbound(0x0008) == InboundMessage::Unknown);
    EXPECT(classifyInbound(0x000E) == InboundMessage::Unknown);
}

static void test_outboundTypeMapping() {
    const TypeSlot cases[] = {
        {MSG_HEARTBEAT_ACK, "heartbeatAck", &WireStats::txHeartbeatAck},
        {MSG_RUMBLE, "rumble", &WireStats::txRumble},
        {MSG_LIGHTBAR, "lightbar", &WireStats::txLightbar},
        {MSG_TRIGGER_EFFECTS, "triggerEffects", &WireStats::txTriggerEffects},
        {MSG_PLAYER_LEDS, "playerLeds", &WireStats::txPlayerLeds},
        {MSG_SPEAKER_AUDIO, "speakerAudio", &WireStats::txSpeakerAudio},
        {MSG_HAPTIC_AUDIO, "hapticAudio", &WireStats::txHapticAudio},
        {MSG_MIC_LED, "micLed", &WireStats::txMicLed},
        {MSG_POINTER_REFUSED, "pointerRefused", &WireStats::txPointerRefused},
        {MSG_SCREEN_STATE, "screenState", &WireStats::txScreenState},
        {MSG_SESSION_CLOSE, "sessionClose", &WireStats::txSessionClose},
    };
    for (const auto& c : cases) {
        TEST(std::string("recordOutbound: ") + c.name + " counts once, with its datagram bytes");
        WireStats w;
        w.recordOutbound(c.type, 40);
        EXPECT_EQ((w.*(c.slot)).load(), (uint64_t)1);
        EXPECT_EQ(w.txPackets.load(), (uint64_t)1);
        EXPECT_EQ(w.txBytes.load(), (uint64_t)40);
        EXPECT_EQ(totalOf(w), (uint64_t)(1 + 1 + 40));
    }

    TEST("recordOutbound: every message the client adapter sends has its own slot");
    WireStats w;
    const size_t n = sizeof(cases) / sizeof(cases[0]);
    for (const auto& c : cases) w.recordOutbound(c.type, 0);
    EXPECT_EQ(w.txPackets.load(), (uint64_t)n);
    EXPECT_EQ(totalOf(w), (uint64_t)(2 * n));
}

static void test_peakLoopSurvivesTheWindowedRead() {
    TEST("observePeakLoopUs: holds the peak across the maxLoopUs exchange that feeds it");
    WireStats w;
    EXPECT_EQ(w.observePeakLoopUs(120), (uint64_t)120);
    EXPECT_EQ(w.observePeakLoopUs(0), (uint64_t)120);
    EXPECT_EQ(w.observePeakLoopUs(90), (uint64_t)120);
    EXPECT_EQ(w.observePeakLoopUs(400), (uint64_t)400);
    EXPECT_EQ(w.observePeakLoopUs(0), (uint64_t)400);

    TEST("observePeakLoopUs: a rebind's reset clears the peak with everything else");
    w.reset();
    EXPECT_EQ(w.observePeakLoopUs(0), (uint64_t)0);
}

static void test_snapshotMirrorsTheCounters() {
    TEST("snapshot(): every field carried across, none crossed over");
    WireStats w;
    w.recordInbound(MSG_MOTION, true);
    w.recordInbound(0x7FFF, false);
    w.recordOutbound(MSG_RUMBLE, 33);
    w.rxRunt.store(4);
    w.rxUnknownToken.store(5);
    w.txSendFailed.store(6);
    w.txUnroutable.store(7);
    w.authNotPaired.store(8);
    w.authBadProof.store(9);
    w.sessionsReaped.store(10);

    const WireCounts c = w.snapshot();
    EXPECT_EQ(c.rx.motion, (uint64_t)1);
    EXPECT_EQ(c.rx.unknownType, (uint64_t)1);
    EXPECT_EQ(c.rx.heartbeat, (uint64_t)0);
    EXPECT_EQ(c.rx.runt, (uint64_t)4);
    EXPECT_EQ(c.rx.unknownToken, (uint64_t)5);
    EXPECT_EQ(c.tx.rumble, (uint64_t)1);
    EXPECT_EQ(c.tx.packets, (uint64_t)1);
    EXPECT_EQ(c.tx.bytes, (uint64_t)33);
    EXPECT_EQ(c.tx.sendFailed, (uint64_t)6);
    EXPECT_EQ(c.tx.unroutable, (uint64_t)7);
    EXPECT_EQ(c.authNotPaired, (uint64_t)8);
    EXPECT_EQ(c.authBadProof, (uint64_t)9);
    EXPECT_EQ(c.sessionsReaped, (uint64_t)10);
    EXPECT_EQ(c.rx.input, (uint64_t)0);
}

struct InboundCase {
    uint16_t wire;
    InboundMessage message;
};

struct OutboundCase {
    uint16_t wire;
    OutboundMessage message;
};

static void test_inboundClassification() {
    TEST("classifyInbound: each client-to-server type names its own message");
    const InboundCase cases[] = {
        {MSG_GAMEPAD_DATA, InboundMessage::GamepadData},
        {MSG_HEARTBEAT_PING, InboundMessage::HeartbeatPing},
        {MSG_MOTION, InboundMessage::Motion},
        {MSG_BATTERY, InboundMessage::Battery},
        {MSG_TOUCHPAD, InboundMessage::Touchpad},
        {MSG_POINTER, InboundMessage::Pointer},
        {MSG_MIC_AUDIO, InboundMessage::MicAudio},
        {MSG_KEYBOARD, InboundMessage::Keyboard},
        {MSG_TEXT, InboundMessage::Text},
        {MSG_POINTER_ABS, InboundMessage::PointerAbs},
        {MSG_POINTER_REL, InboundMessage::PointerRel},
        {MSG_TOUCH, InboundMessage::Touch},
        {MSG_PEN, InboundMessage::Pen},
        {MSG_CLIPBOARD, InboundMessage::Clipboard},
        {MSG_SESSION_MODE, InboundMessage::SessionMode},
    };
    for (const auto& c : cases) EXPECT(classifyInbound(c.wire) == c.message);

    TEST("classifyInbound: of all 65536 wire values, only those fifteen are known");
    int known = 0;
    for (uint32_t v = 0; v <= 0xFFFFU; v++) {
        if (classifyInbound(static_cast<uint16_t>(v)) != InboundMessage::Unknown) known++;
    }
    EXPECT_EQ(known, 15);

    TEST("classifyInbound: a server-to-client type arriving inbound is unknown");
    EXPECT(classifyInbound(MSG_HEARTBEAT_ACK) == InboundMessage::Unknown);
    EXPECT(classifyInbound(MSG_RUMBLE) == InboundMessage::Unknown);
    EXPECT(classifyInbound(MSG_SESSION_CLOSE) == InboundMessage::Unknown);
}

static void test_outboundClassification() {
    TEST("classifyOutbound: each server-to-client type names its own message");
    const OutboundCase cases[] = {
        {MSG_HEARTBEAT_ACK, OutboundMessage::HeartbeatAck},
        {MSG_RUMBLE, OutboundMessage::Rumble},
        {MSG_LIGHTBAR, OutboundMessage::Lightbar},
        {MSG_TRIGGER_EFFECTS, OutboundMessage::TriggerEffects},
        {MSG_PLAYER_LEDS, OutboundMessage::PlayerLeds},
        {MSG_SPEAKER_AUDIO, OutboundMessage::SpeakerAudio},
        {MSG_HAPTIC_AUDIO, OutboundMessage::HapticAudio},
        {MSG_MIC_LED, OutboundMessage::MicLed},
        {MSG_POINTER_REFUSED, OutboundMessage::PointerRefused},
        {MSG_SCREEN_STATE, OutboundMessage::ScreenState},
        {MSG_CLIPBOARD, OutboundMessage::Clipboard},
        {MSG_SESSION_MODE, OutboundMessage::SessionMode},
        {MSG_SESSION_CLOSE, OutboundMessage::SessionClose},
    };
    for (const auto& c : cases) EXPECT(classifyOutbound(c.wire) == c.message);

    TEST("classifyOutbound: of all 65536 wire values, only those thirteen are known");
    int known = 0;
    for (uint32_t v = 0; v <= 0xFFFFU; v++) {
        if (classifyOutbound(static_cast<uint16_t>(v)) != OutboundMessage::Unknown) known++;
    }
    EXPECT_EQ(known, 13);

    TEST("recordOutbound: a type with no slot counts its packet and bytes only");
    WireStats w;
    w.recordOutbound(0x7FFF, 12);
    EXPECT_EQ(w.txPackets.load(), (uint64_t)1);
    EXPECT_EQ(w.txBytes.load(), (uint64_t)12);
    EXPECT_EQ(totalOf(w), (uint64_t)(1 + 12));
}

int main() {
    return satellite::test::runMain("test_wire_stats", [] {
        std::cout << "Running wire stats tests...\n\n";
        test_resetCoversEveryCounter();
        test_inboundClassification();
        test_outboundClassification();
        test_inboundTypeMapping();
        test_screenHeartbeatCountsBesideTheHeartbeat();
        test_inboundGamepadIsLeftToTheHotPath();
        test_inboundRejectionSplit();
        test_outboundTypeMapping();
        test_peakLoopSurvivesTheWindowedRead();
        test_snapshotMirrorsTheCounters();
    });
}
