// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

#include <array>
#include <cstdint>

namespace satellite {

// The message type arrives as a 16-bit wire field and may hold any value, so it
// stays a uint16_t until it is classified here. A value the protocol does not
// name is Unknown, never an enumerator it does not have.
enum class InboundMessage : uint8_t {
    GamepadData,
    HeartbeatPing,
    Motion,
    Battery,
    Touchpad,
    Pointer,
    MicAudio,
    Keyboard,
    Text,
    PointerAbs,
    PointerRel,
    Touch,
    Pen,
    Clipboard,
    SessionMode,
    Unknown,
};

// What the server sends. The type is the server's own, but the counters take it
// as the wire field it is written into, and a type with no slot of its own is
// Unknown there too.
enum class OutboundMessage : uint8_t {
    HeartbeatAck,
    Rumble,
    Lightbar,
    TriggerEffects,
    PlayerLeds,
    SpeakerAudio,
    HapticAudio,
    MicLed,
    PointerRefused,
    ScreenState,
    SessionClose,
    Clipboard,
    SessionMode,
    Unknown,
};

struct InboundMessageType {
    uint16_t wire;
    InboundMessage message;
};

struct OutboundMessageType {
    uint16_t wire;
    OutboundMessage message;
};

// Gamepad data first: it is nearly every datagram, so the hot path matches on
// the first entry.
inline constexpr std::array<InboundMessageType, 15> INBOUND_MESSAGES{{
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
}};

inline constexpr std::array<OutboundMessageType, 13> OUTBOUND_MESSAGES{{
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
    {MSG_SESSION_CLOSE, OutboundMessage::SessionClose},
    {MSG_CLIPBOARD, OutboundMessage::Clipboard},
    {MSG_SESSION_MODE, OutboundMessage::SessionMode},
}};

constexpr InboundMessage classifyInbound(uint16_t wire) {
    for (const InboundMessageType& t : INBOUND_MESSAGES) {
        if (t.wire == wire) return t.message;
    }
    return InboundMessage::Unknown;
}

constexpr OutboundMessage classifyOutbound(uint16_t wire) {
    for (const OutboundMessageType& t : OUTBOUND_MESSAGES) {
        if (t.wire == wire) return t.message;
    }
    return OutboundMessage::Unknown;
}

} // namespace satellite
