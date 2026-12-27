// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"
#include "core/wire_message.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace satellite {

struct RxCounts {
    uint64_t input = 0;
    uint64_t heartbeat = 0;
    uint64_t screenHeartbeat = 0;
    uint64_t motion = 0;
    uint64_t battery = 0;
    uint64_t pointer = 0;
    uint64_t micAudio = 0;
    uint64_t malformed = 0;
    uint64_t unknownType = 0;
    uint64_t runt = 0;
    uint64_t unknownToken = 0;
};

struct TxCounts {
    uint64_t packets = 0;
    uint64_t bytes = 0;
    uint64_t heartbeatAck = 0;
    uint64_t rumble = 0;
    uint64_t lightbar = 0;
    uint64_t triggerEffects = 0;
    uint64_t playerLeds = 0;
    uint64_t speakerAudio = 0;
    uint64_t hapticAudio = 0;
    uint64_t micLed = 0;
    uint64_t pointerRefused = 0;
    uint64_t screenState = 0;
    uint64_t sessionClose = 0;
    uint64_t unroutable = 0;
    uint64_t encryptFailed = 0;
    uint64_t oversize = 0;
    uint64_t sendFailed = 0;
};

struct WireCounts {
    RxCounts rx;
    TxCounts tx;
    uint64_t authNotPaired = 0;
    uint64_t authBadProof = 0;
    uint64_t sessionsReaped = 0;
};

struct WireStats {
    std::atomic<uint64_t> rxHeartbeat{0};
    std::atomic<uint64_t> rxScreenHeartbeat{0};
    std::atomic<uint64_t> rxMotion{0};
    std::atomic<uint64_t> rxBattery{0};
    std::atomic<uint64_t> rxPointer{0};
    std::atomic<uint64_t> rxMicAudio{0};
    std::atomic<uint64_t> rxMalformed{0};
    std::atomic<uint64_t> rxUnknownType{0};
    std::atomic<uint64_t> rxRunt{0};
    std::atomic<uint64_t> rxUnknownToken{0};
    std::atomic<uint32_t> rxUnknownTokenSender{0};

    std::atomic<uint64_t> txPackets{0};
    std::atomic<uint64_t> txBytes{0};
    std::atomic<uint64_t> txHeartbeatAck{0};
    std::atomic<uint64_t> txRumble{0};
    std::atomic<uint64_t> txLightbar{0};
    std::atomic<uint64_t> txTriggerEffects{0};
    std::atomic<uint64_t> txPlayerLeds{0};
    std::atomic<uint64_t> txSpeakerAudio{0};
    std::atomic<uint64_t> txHapticAudio{0};
    std::atomic<uint64_t> txMicLed{0};
    std::atomic<uint64_t> txPointerRefused{0};
    std::atomic<uint64_t> txScreenState{0};
    std::atomic<uint64_t> txSessionClose{0};
    std::atomic<uint64_t> txUnroutable{0};
    std::atomic<uint64_t> txEncryptFailed{0};
    std::atomic<uint64_t> txOversize{0};
    std::atomic<uint64_t> txSendFailed{0};

    std::atomic<uint64_t> authNotPaired{0};
    std::atomic<uint64_t> authBadProof{0};
    std::atomic<uint64_t> sessionsReaped{0};
    std::atomic<uint64_t> peakLoopUs{0};

    // A known type the dispatcher refused failed its length guard (malformed);
    // anything else is a type this server does not take (unknown).
    void recordInbound(uint16_t msgType, bool handled) {
        const InboundMessage message = classifyInbound(msgType);
        if (!handled) {
            bump(message == InboundMessage::Unknown ? rxUnknownType : rxMalformed);
            return;
        }
        recordHandled(message);
    }

    // Beside the heartbeat's own count: how many of them carried a screen epoch.
    void recordScreenHeartbeat() { bump(rxScreenHeartbeat); }

    void recordOutbound(uint16_t msgType, size_t datagramBytes) {
        bump(txPackets);
        txBytes.fetch_add(static_cast<uint64_t>(datagramBytes), std::memory_order_relaxed);
        recordSent(classifyOutbound(msgType));
    }

    WireCounts snapshot() const {
        WireCounts c;
        c.rx.heartbeat = read(rxHeartbeat);
        c.rx.screenHeartbeat = read(rxScreenHeartbeat);
        c.rx.motion = read(rxMotion);
        c.rx.battery = read(rxBattery);
        c.rx.pointer = read(rxPointer);
        c.rx.micAudio = read(rxMicAudio);
        c.rx.malformed = read(rxMalformed);
        c.rx.unknownType = read(rxUnknownType);
        c.rx.runt = read(rxRunt);
        c.rx.unknownToken = read(rxUnknownToken);
        c.tx.packets = read(txPackets);
        c.tx.bytes = read(txBytes);
        c.tx.heartbeatAck = read(txHeartbeatAck);
        c.tx.rumble = read(txRumble);
        c.tx.lightbar = read(txLightbar);
        c.tx.triggerEffects = read(txTriggerEffects);
        c.tx.playerLeds = read(txPlayerLeds);
        c.tx.speakerAudio = read(txSpeakerAudio);
        c.tx.hapticAudio = read(txHapticAudio);
        c.tx.micLed = read(txMicLed);
        c.tx.pointerRefused = read(txPointerRefused);
        c.tx.screenState = read(txScreenState);
        c.tx.sessionClose = read(txSessionClose);
        c.tx.unroutable = read(txUnroutable);
        c.tx.encryptFailed = read(txEncryptFailed);
        c.tx.oversize = read(txOversize);
        c.tx.sendFailed = read(txSendFailed);
        c.authNotPaired = read(authNotPaired);
        c.authBadProof = read(authBadProof);
        c.sessionsReaped = read(sessionsReaped);
        return c;
    }

    uint64_t observePeakLoopUs(uint64_t sampleUs) {
        uint64_t prev = peakLoopUs.load(std::memory_order_relaxed);
        while (sampleUs > prev &&
               !peakLoopUs.compare_exchange_weak(prev, sampleUs, std::memory_order_relaxed)) {}
        return sampleUs > prev ? sampleUs : prev;
    }

    template <typename Fn> void forEachCounter(Fn&& fn) {
        fn(rxHeartbeat);
        fn(rxScreenHeartbeat);
        fn(rxMotion);
        fn(rxBattery);
        fn(rxPointer);
        fn(rxMicAudio);
        fn(rxMalformed);
        fn(rxUnknownType);
        fn(rxRunt);
        fn(rxUnknownToken);
        fn(txPackets);
        fn(txBytes);
        fn(txHeartbeatAck);
        fn(txRumble);
        fn(txLightbar);
        fn(txTriggerEffects);
        fn(txPlayerLeds);
        fn(txSpeakerAudio);
        fn(txHapticAudio);
        fn(txMicLed);
        fn(txPointerRefused);
        fn(txScreenState);
        fn(txSessionClose);
        fn(txUnroutable);
        fn(txEncryptFailed);
        fn(txOversize);
        fn(txSendFailed);
        fn(authNotPaired);
        fn(authBadProof);
        fn(sessionsReaped);
        fn(peakLoopUs);
    }

    void reset() {
        forEachCounter([](std::atomic<uint64_t>& c) { c.store(0, std::memory_order_relaxed); });
        rxUnknownTokenSender.store(0, std::memory_order_relaxed);
    }

  private:
    // Gamepad data is counted where it is submitted (g_submitOk / g_submitFail).
    void recordHandled(InboundMessage message) {
        switch (message) {
        case InboundMessage::HeartbeatPing:
            bump(rxHeartbeat);
            break;
        case InboundMessage::Motion:
            bump(rxMotion);
            break;
        case InboundMessage::Battery:
            bump(rxBattery);
            break;
        case InboundMessage::Touchpad:
        case InboundMessage::Pointer:
        case InboundMessage::PointerAbs:
        case InboundMessage::PointerRel:
        case InboundMessage::Keyboard:
        case InboundMessage::Text:
        case InboundMessage::Touch:
        case InboundMessage::Pen:
            bump(rxPointer);
            break;
        case InboundMessage::MicAudio:
            bump(rxMicAudio);
            break;
        case InboundMessage::Clipboard:
        case InboundMessage::SessionMode:
        case InboundMessage::GamepadData:
        case InboundMessage::Unknown:
            break;
        }
    }

    void recordSent(OutboundMessage message) {
        switch (message) {
        case OutboundMessage::HeartbeatAck:
            bump(txHeartbeatAck);
            break;
        case OutboundMessage::Rumble:
            bump(txRumble);
            break;
        case OutboundMessage::Lightbar:
            bump(txLightbar);
            break;
        case OutboundMessage::TriggerEffects:
            bump(txTriggerEffects);
            break;
        case OutboundMessage::PlayerLeds:
            bump(txPlayerLeds);
            break;
        case OutboundMessage::SpeakerAudio:
            bump(txSpeakerAudio);
            break;
        case OutboundMessage::HapticAudio:
            bump(txHapticAudio);
            break;
        case OutboundMessage::MicLed:
            bump(txMicLed);
            break;
        case OutboundMessage::PointerRefused:
            bump(txPointerRefused);
            break;
        case OutboundMessage::ScreenState:
            bump(txScreenState);
            break;
        case OutboundMessage::SessionClose:
            bump(txSessionClose);
            break;
        case OutboundMessage::Clipboard:
        case OutboundMessage::SessionMode:
        case OutboundMessage::Unknown:
            break;
        }
    }

    static void bump(std::atomic<uint64_t>& c) { c.fetch_add(1, std::memory_order_relaxed); }
    static uint64_t read(const std::atomic<uint64_t>& c) {
        return c.load(std::memory_order_relaxed);
    }
};

inline WireStats g_wire;

} // namespace satellite
