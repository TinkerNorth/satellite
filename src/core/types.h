// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure domain types: no Windows, Winsock, or platform gamepad headers.
#pragma once

#include "core/bits.h"
#include "core/byte_order.h"

#include "core/version.h"
#include "core/audio/audio_codec.h"
#include "core/audio/audio_jitter.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <array>
#include <vector>
#include <chrono>

inline const char* APP_NAME = "satellite";
inline const char* APP_TITLE = "Satellite";

#ifdef SATELLITE_VERSION_RESOLVED
inline const char* SATELLITE_VERSION = SATELLITE_VERSION_RESOLVED;
#else
inline const char* SATELLITE_VERSION = SATELLITE_VERSION_STRING;
#endif

inline const int DEFAULT_UDP_PORT = 9876;
inline const int DEFAULT_WEB_PORT = 9877;
// 9878 was the protocol-0 plaintext pairing listener; deleted, never reuse.
inline const int RETIRED_PAIRING_PORT = 9878;
inline const int DEFAULT_DISC_PORT = 9879;
// The media lane (the PC's picture and sound), its own UDP socket.
inline const int DEFAULT_SCREEN_PORT = 9880;
// RFC 6762: every mDNS responder binds it, so no other listener here may.
inline const int MDNS_PORT = 5353;
// Sender-facing API (pairing + connections), HTTPS on 0.0.0.0: the only TCP
// port a LAN sender connects to. The admin UI on DEFAULT_WEB_PORT is 127.0.0.1.
inline const int DEFAULT_CLIENT_PORT = 9443;

// Drives the `state` strings on /api/connections, /api/devices, /api/pin/status.
enum class DeviceLinkState : uint8_t {
    Paired,        // in pairedDevices, no live connection
    Linking,       // PUT /api/connections handshake in flight
    Active,        // live connection, packets arriving recently
    NotResponding, // was Active, lastPacketTime > stalling threshold,
                   // not yet reaped
};

// PINs rotate on a fixed period; the outgoing PIN stays accepted as "previous"
// for one more period.
enum class PinState : uint8_t {
    PinClosed, // pairing window closed; operator must explicitly open a 120 s window
    PinActive, // operator-opened 120 s pairing window is live
    PinPaired, // a device just consumed a PIN
    PinBurned, // wrong guess burned the active PIN; exponential backoff active
};

// Per-controller pipeline state. The APPLY_* codes enumerate failures; this
// adds the success/transient side.
enum class ControllerState : uint8_t {
    Source,      // physical pad detected on client, not yet forwarded
    Registering, // descriptor PUT in flight
    Allocating,  // descriptor accepted, backend creating the virtual device
    Live,        // virtual device exists, reports flowing
    Quiet,       // Live, but no input recently
    Detached,    // slot deleted, virtual being torn down
    Failed,      // descriptor apply returned an APPLY_ERR_* code
    Disabled,    // Live, but its host's user disabled the virtual device
};

// A connection enters NotResponding after ~2 heartbeat intervals without a
// decrypted packet but before the reaper evicts it (* HEARTBEAT_MISS_MAX).
inline const int HEARTBEAT_STALL_FACTOR = 2;

// Lowercase wire strings; the dashboard maps them onto chip text.
inline const char* deviceLinkStateName(DeviceLinkState s) {
    switch (s) {
    case DeviceLinkState::Paired:
        return "paired";
    case DeviceLinkState::Linking:
        return "linking";
    case DeviceLinkState::Active:
        return "active";
    case DeviceLinkState::NotResponding:
        return "notResponding";
    }
    return "paired";
}

inline const char* pinStateName(PinState s) {
    switch (s) {
    case PinState::PinClosed:
        return "closed";
    case PinState::PinActive:
        return "active";
    case PinState::PinPaired:
        return "paired";
    case PinState::PinBurned:
        return "burned";
    }
    return "closed";
}

inline const char* controllerStateName(ControllerState s) {
    switch (s) {
    case ControllerState::Source:
        return "source";
    case ControllerState::Registering:
        return "registering";
    case ControllerState::Allocating:
        return "allocating";
    case ControllerState::Live:
        return "live";
    case ControllerState::Quiet:
        return "quiet";
    case ControllerState::Detached:
        return "detached";
    case ControllerState::Failed:
        return "failed";
    case ControllerState::Disabled:
        return "disabled";
    }
    return "live";
}

// What the admin API names a connection's controller: Live, Detached,
// Disabled, or Failed for one its backend refused; the other states are not
// threaded through SessionService yet.
inline ControllerState controllerStateFor(bool active, bool pluggedIn, bool disabled) {
    if (!active) return ControllerState::Detached;
    if (!pluggedIn) return ControllerState::Failed;
    return disabled ? ControllerState::Disabled : ControllerState::Live;
}

// A serial whose unconfirmed unplug a backend has since seen through.
struct SettledSerial {
    uint32_t serial = 0;
    std::string backend;
};

// What the host's user has disabled of a virtual pad (Windows' Device
// Manager), each of its presentations on its own: the pad is held only when
// every presentation that takes input is.
struct HostDisabled {
    bool input = false;  // every input presentation: the backend writes the pad nothing
    bool hid = false;    // its HID game controller
    bool xinput = false; // its XInput device
    bool audio = false;  // its audio function: the backend holds its microphone
};

// The presentations the admin API names as disabled in Windows.
inline constexpr const char* HOST_PART_HID = "hid";
inline constexpr const char* HOST_PART_XINPUT = "xinput";
inline constexpr const char* HOST_PART_AUDIO = "audio";

// The ones the controller's state does not already say: its HID game
// controller or XInput device while the other still takes input, and its audio
// function, which holds the microphone whatever the input does.
inline std::vector<const char*> disabledInWindows(const HostDisabled& d) {
    std::vector<const char*> parts;
    if (!d.input && d.hid) parts.push_back(HOST_PART_HID);
    if (!d.input && d.xinput) parts.push_back(HOST_PART_XINPUT);
    if (d.audio) parts.push_back(HOST_PART_AUDIO);
    return parts;
}

// REST + wire protocol versions (docs/contract.md §Versioning). The satellite accepts
// the whole [PROTOCOL_VERSION_MIN, PROTOCOL_VERSION] range, settles each session on the
// client's offer (absent counts as 1), and warns that an older client should update for
// the full feature set. Offers outside the range get 409 + {"supported", "supportedMin"}
// so the rejected side knows which end must update.
// v2 reshaped MSG_TOUCHPAD into the pointer frame (buttons byte + wheel).
// v3 added the HAPTIC_AUDIO return path (0x0015 + CAP_HAPTIC_AUDIO). No frame
// shape changed, so a v2 session sees byte-identical traffic; the bump exists
// because v2 shipped, and a released version is not extended in place.
// v4 appended the extended-buttons word to MSG_GAMEPAD_DATA (17 bytes).
// v5 added session-scoped MSG_POINTER (0x0016, 18-byte v2 pointer payload
// without ctrlIdx), MSG_POINTER_REFUSED (0x0017, 1-byte UIPI status), and the
// explicit allowMouseControl host policy (deny reason "disabledByHost").
// v6 added the PC's screen, sound and apps: the hostFeatures.screen grant, the
// media lane on its own port, the 4-byte MSG_HEARTBEAT_PING and MSG_SCREEN_STATE.
// v7 adds additive desktop/keyboard/touch/pen/clipboard/session-mode opcodes
// (0x0019..0x0020), microsecond high-polling-rate pointer timing (24 B 0x0016),
// 32-byte HKDF session salts, explicit pairing windows with 1-guess burn + QR +
// SPAKE2+, 5.1/7.1 Opus multistream, AV1/4:4:4/standard cursor flags, local game
// library discovery, and Game vs. Desktop session mode.
// v8 adds multi-stream hosting (up to 16 concurrent native/Cast/GameStream
// streams, up to 8 virtual displays via satdisplay 1.2, per-stream input
// policies and audio routing, strict 2-step SPAKE2+ confirmation, and
// aspect-safe artwork manifests).
inline const int PROTOCOL_VERSION = 8;
inline const int PROTOCOL_VERSION_MIN = 1;
inline const int PROTOCOL_VERSION_POINTER_V5 = 5;
inline const int PROTOCOL_VERSION_SCREEN = 6;
inline const int PROTOCOL_VERSION_V7 = 7;
inline const int PROTOCOL_VERSION_V8 = 8;

// Protocol message types (UDP streams + authenticated notifications only;
// topology mutation is REST-only per docs/contract.md).
inline const uint16_t MSG_GAMEPAD_DATA = 0x0001;
// Empty, or screenEpoch(u32 BE) from a protocol 6 session that holds the screen
// grant: read by length.
inline const uint16_t MSG_HEARTBEAT_PING = 0x0002;
inline const int HEARTBEAT_SCREEN_EPOCH_BYTES = 4;
// Enriched ack: backendAvailable(1) + totalActiveControllers(1) + epoch(u16 BE)
// + active-controller bitmap(u16 BE). Byte 0 (`backendAvailable`) carries the
// lazy bus-open state (`isBusOpen()`), so 0 with totalActiveControllers == 0
// means idle/closed rather than a missing driver. The epoch/bitmap pair is the
// client's reconcile trigger for involuntary server-side topology changes.
inline const uint16_t MSG_HEARTBEAT_ACK = 0x0003;
inline const uint16_t MSG_RUMBLE = 0x0009;
inline const uint16_t MSG_MOTION = 0x000A;
inline const uint16_t MSG_BATTERY = 0x000B;
inline const uint16_t MSG_TOUCHPAD = 0x000C;
inline const uint16_t MSG_LIGHTBAR = 0x000D;
// Best-effort close notify, sent encrypted BEFORE teardown. Only valid while
// the session key exists (an unauthenticated close would be a spoofable DoS);
// after teardown the only safe channel is REST status codes.
inline const uint16_t MSG_SESSION_CLOSE = 0x000F;
// DualSense trigger-effect passthrough (server to client). The raw 11-byte
// effect blocks a game wrote to the virtual DualSense, forwarded verbatim so
// the sender can replay them into a physical DualSense; the satellite never
// interprets the effect modes. 0x000E was the deleted CAPS_UPDATE and is
// never reused.
inline const uint16_t MSG_TRIGGER_EFFECTS = 0x0010;
// Player-indicator LEDs (server to client): bitmask, bit 0 = leftmost LED.
inline const uint16_t MSG_PLAYER_LEDS = 0x0011;
// Controller audio, the emulated pad's own endpoints (never game audio).
// Payload of both audio messages: ctrlIdx(1) + seq(u16 BE) + one Opus packet
// (the rest of the frame). One packet per message, 20 ms, 48 kHz.
//   MSG_MIC_AUDIO     client to server: the pad's headset mic, mono.
//   MSG_SPEAKER_AUDIO server to client: the pad's speaker/headset out, stereo.
// `seq` wraps and exists ONLY for gap detection and late-drop inside the
// receiver's 2-frame reorder window; there are no acks and no retransmits (the
// contract's lossy-telemetry doctrine), Opus in-band FEC + PLC conceal loss.
inline const uint16_t MSG_MIC_AUDIO = 0x0012;
inline const uint16_t MSG_SPEAKER_AUDIO = 0x0013;
// Mic-mute LED (server to client): ctrlIdx(1) + state(1), MIC_LED_STATE_*.
// Sourced from the game's DS5 output report and coalesced last-value-wins like
// MSG_LIGHTBAR. Gated on CAP_MIC, not a cap of its own: a mute lamp without a
// microphone behind it is dead metal.
inline const uint16_t MSG_MIC_LED = 0x0014;
// HD haptics (server to client): channels 3/4 of the DualSense's 4-channel OUT
// stream, i.e. the waveform a game plays into the pad's two voice-coil
// actuators. Same payload shape and cadence as MSG_SPEAKER_AUDIO (ctrlIdx +
// seq + one 20 ms stereo Opus packet, left actuator on channel 1), and the
// same lossy doctrine. Gated on CAP_HAPTIC_AUDIO: a client that can play the
// waveform into its pad's own audio function advertises it; one that cannot
// leaves it off and gets the host-side reduction to MSG_RUMBLE instead
// (SessionService::handleHapticAudioFromBackend), so a pad with plain motors
// still feels a game that only ever speaks haptics.
inline const uint16_t MSG_HAPTIC_AUDIO = 0x0015;
// Session-scoped relative pointer (client to server, protocol 5): strictly the
// 18-byte v2 pointer payload (TOUCHPAD_WIRE_PAYLOAD_BYTES_V2) with NO leading
// ctrlIdx byte, so mouse control works with 0 bound controllers.
inline const uint16_t MSG_POINTER = 0x0016;
// Host pointer injection refusal status (server to client, protocol 5):
// 1-byte state (POINTER_REFUSED_ACTIVE = 1 when OS/UIPI drops pointer input,
// POINTER_REFUSED_CLEARED = 0 when injection succeeds again).
inline const uint16_t MSG_POINTER_REFUSED = 0x0017;

inline const int POINTER_REFUSED_WIRE_PAYLOAD_BYTES = 1;
inline const uint8_t POINTER_REFUSED_CLEARED = 0;
inline const uint8_t POINTER_REFUSED_ACTIVE = 1;

// The PC's screen epoch now (server to client, protocol 6): screenEpoch(u32 BE).
// Only for sessions that hold the screen grant; the client then reads
// GET /api/screen.
inline const uint16_t MSG_SCREEN_STATE = 0x0018;
inline const int SCREEN_STATE_WIRE_PAYLOAD_BYTES = 4;

// Protocol 7 additive UDP 9876 opcodes (0x0018 MSG_SCREEN_STATE preserved untouched).
inline const uint16_t MSG_KEYBOARD = 0x0019;
inline const uint16_t MSG_TEXT = 0x001A;
inline const uint16_t MSG_POINTER_ABS = 0x001B;
inline const uint16_t MSG_POINTER_REL = 0x001C;
inline const uint16_t MSG_TOUCH = 0x001D;
inline const uint16_t MSG_PEN = 0x001E;
inline const uint16_t MSG_CLIPBOARD = 0x001F;
inline const uint16_t MSG_SESSION_MODE = 0x0020;

inline const int KEYBOARD_WIRE_PAYLOAD_BYTES = 10;
inline const int TEXT_WIRE_HEADER_BYTES = 4;
inline const int TEXT_WIRE_MAX_UTF8_BYTES = 256;
inline const int POINTER_ABS_WIRE_PAYLOAD_BYTES = 16;
inline const int POINTER_REL_WIRE_PAYLOAD_BYTES = 14;
inline const int TOUCH_WIRE_HEADER_BYTES = 4;
inline const int TOUCH_POINT_WIRE_BYTES = 14;
inline const int TOUCH_MAX_POINTS = 10;
inline const int PEN_WIRE_PAYLOAD_BYTES = 18;
inline const int CLIPBOARD_WIRE_HEADER_BYTES = 10;
inline const uint32_t CLIPBOARD_MAX_BYTES = 65536;
inline const uint16_t CLIPBOARD_MAX_CHUNKS = 47;
inline const uint8_t CLIPBOARD_MIME_TEXT_PLAIN = 0;
inline const uint8_t CLIPBOARD_FLAG_REQUEST_SYNC = 0x01;
inline const uint8_t CLIPBOARD_FLAG_ACK = 0x02;
inline const int SESSION_MODE_WIRE_PAYLOAD_BYTES = 8;

inline const uint8_t KEYBOARD_FLAG_DOWN = 0x01;
inline const uint8_t KEYBOARD_FLAG_REPEAT = 0x02;
inline const uint8_t KEYBOARD_FLAG_RELEASE_ALL = 0x04;

inline const uint8_t POINTER_ABS_FLAG_HAS_MOVE = 0x01;
inline const uint8_t POINTER_ABS_FLAG_HAS_BUTTONS = 0x02;
inline const uint8_t POINTER_ABS_FLAG_HAS_SCROLL = 0x04;

inline const uint8_t POINTER_REL_FLAG_RAW_GAME = 0x01;
inline const uint8_t POINTER_REL_FLAG_HAS_BUTTONS = 0x02;

inline const uint8_t SESSION_MODE_DESKTOP = 0;
inline const uint8_t SESSION_MODE_GAME = 1;
inline const uint8_t SESSION_MODE_REASON_AUTO_APP = 0;
inline const uint8_t SESSION_MODE_REASON_USER_OVERRIDE = 1;
inline const uint8_t SESSION_MODE_REASON_GAME_LAUNCHED = 2;
inline const uint8_t SESSION_MODE_REASON_GAME_EXITED = 3;
inline const uint16_t SESSION_MODE_FLAG_CURSOR_SEPARATE = 0x0001;
inline const uint16_t SESSION_MODE_FLAG_HDR_ACTIVE = 0x0002;

struct KeyboardReport {
    uint16_t hidUsage = 0;
    uint8_t flags = 0;
    uint8_t modifiers = 0;
    uint16_t seq = 0;
    uint32_t eventTimeUs = 0;
};

struct TextReport {
    uint16_t seq = 0;
    uint16_t utf8Len = 0;
    std::array<char, TEXT_WIRE_MAX_UTF8_BYTES> utf8{};

    std::string_view text() const noexcept { return {utf8.data(), utf8Len}; }
};

// Mouse button levels for one injected pointer frame. Levels, not edges: the
// adapter tracks state and emits press/release only on change.
struct MouseButtons {
    bool left = false;
    bool right = false;
    bool middle = false;
    bool back = false;
    bool forward = false;
};

struct PointerAbsReport {
    uint16_t xNorm = 0;
    uint16_t yNorm = 0;
    MouseButtons buttons{};
    uint8_t flags = 0;
    int16_t wheelV = 0;
    int16_t wheelH = 0;
    uint16_t seq = 0;
    uint32_t eventTimeUs = 0;
};

struct PointerRelReport {
    int16_t dx = 0;
    int16_t dy = 0;
    MouseButtons buttons{};
    uint8_t flags = 0;
    int16_t wheelV = 0;
    int16_t wheelH = 0;
    uint32_t eventTimeUs = 0;
};

struct TouchPoint {
    uint32_t pointerId = 0;
    uint8_t eventType = 0; // 1=down, 2=move, 3=up, 4=cancel, 5=hover
    uint8_t rotationDeg = 0xFF;
    uint16_t xNorm = 0;
    uint16_t yNorm = 0;
    uint16_t pressure = 0;
    uint16_t contactRadius = 0;
};

struct TouchReport {
    uint8_t contactCount = 0;
    uint8_t flags = 0;
    std::array<TouchPoint, TOUCH_MAX_POINTS> points{};
};

struct PenReport {
    uint8_t eventType = 0; // 1=down, 2=move, 3=up, 4=hover, 5=leave, 6=cancel
    uint8_t toolAndBtns =
        0; // low nibble tool (1=pen,2=eraser); b4=tip,b5=barrel1,b6=barrel2,b7=inv
    uint16_t xNorm = 0;
    uint16_t yNorm = 0;
    uint16_t pressure = 0;
    int16_t tiltXDeg = 0x7FFF;
    int16_t tiltYDeg = 0x7FFF;
    uint16_t rotationDeg = 0xFFFF;
    uint32_t eventTimeUs = 0;
};

inline constexpr size_t CLIPBOARD_MAX_CHUNK_BYTES = 1400U;

struct ClipboardMessage {
    uint32_t transferId = 0;
    uint16_t chunkIdx = 0;
    uint16_t chunkTotal = 0;
    uint8_t flags = 0;
    uint8_t mimeType = CLIPBOARD_MIME_TEXT_PLAIN;
    uint16_t utf8Len = 0;
    std::array<char, CLIPBOARD_MAX_CHUNK_BYTES> utf8Chunk{};

    std::string_view chunk() const noexcept { return {utf8Chunk.data(), utf8Len}; }
};

struct SessionModeMessage {
    uint8_t mode = SESSION_MODE_DESKTOP;
    uint8_t reason = SESSION_MODE_REASON_AUTO_APP;
    uint16_t flags = 0;
    uint32_t screenEpoch = 0;
};

inline MouseButtons decodeMouseButtonsByte(uint8_t b) {
    MouseButtons out;
    out.left = satellite::bits::anySet(b, 0x01U);
    out.right = satellite::bits::anySet(b, 0x02U);
    out.middle = satellite::bits::anySet(b, 0x04U);
    out.back = satellite::bits::anySet(b, 0x08U);
    out.forward = satellite::bits::anySet(b, 0x10U);
    return out;
}

inline KeyboardReport decodeKeyboardReport(const uint8_t* p) {
    KeyboardReport r;
    r.hidUsage = satellite::readLE16(p + 0);
    r.flags = p[2];
    r.modifiers = p[3];
    r.seq = satellite::readLE16(p + 4);
    r.eventTimeUs = satellite::readLE32(p + 6);
    return r;
}

inline PointerAbsReport decodePointerAbsReport(const uint8_t* p) {
    PointerAbsReport r;
    r.xNorm = satellite::readLE16(p + 0);
    r.yNorm = satellite::readLE16(p + 2);
    r.buttons = decodeMouseButtonsByte(p[4]);
    r.flags = p[5];
    r.wheelV = satellite::readLE16s(p + 6);
    r.wheelH = satellite::readLE16s(p + 8);
    r.seq = satellite::readLE16(p + 10);
    r.eventTimeUs = satellite::readLE32(p + 12);
    return r;
}

inline PointerRelReport decodePointerRelReport(const uint8_t* p) {
    PointerRelReport r;
    r.dx = satellite::readLE16s(p + 0);
    r.dy = satellite::readLE16s(p + 2);
    r.buttons = decodeMouseButtonsByte(p[4]);
    r.flags = p[5];
    r.wheelV = satellite::readLE16s(p + 6);
    r.wheelH = satellite::readLE16s(p + 8);
    r.eventTimeUs = satellite::readLE32(p + 10);
    return r;
}

inline TouchReport decodeTouchReport(const uint8_t* p, size_t len) {
    TouchReport r;
    if (len < static_cast<size_t>(TOUCH_WIRE_HEADER_BYTES)) return r;
    const uint8_t declared = p[0];
    r.flags = p[1];
    const size_t avail = (len - static_cast<size_t>(TOUCH_WIRE_HEADER_BYTES)) /
                         static_cast<size_t>(TOUCH_POINT_WIRE_BYTES);
    const size_t n =
        std::min({static_cast<size_t>(declared), avail, static_cast<size_t>(TOUCH_MAX_POINTS)});
    r.contactCount = static_cast<uint8_t>(n);
    for (size_t i = 0; i < n; i++) {
        const uint8_t* q = p + TOUCH_WIRE_HEADER_BYTES + i * TOUCH_POINT_WIRE_BYTES;
        TouchPoint& pt = r.points[i];
        pt.pointerId = satellite::readLE32(q + 0);
        pt.eventType = q[4];
        pt.rotationDeg = q[5];
        pt.xNorm = satellite::readLE16(q + 6);
        pt.yNorm = satellite::readLE16(q + 8);
        pt.pressure = satellite::readLE16(q + 10);
        pt.contactRadius = satellite::readLE16(q + 12);
    }
    return r;
}

inline PenReport decodePenReport(const uint8_t* p) {
    PenReport r;
    r.eventType = p[0];
    r.toolAndBtns = p[1];
    r.xNorm = satellite::readLE16(p + 2);
    r.yNorm = satellite::readLE16(p + 4);
    r.pressure = satellite::readLE16(p + 6);
    r.tiltXDeg = satellite::readLE16s(p + 8);
    r.tiltYDeg = satellite::readLE16s(p + 10);
    r.rotationDeg = satellite::readLE16(p + 12);
    r.eventTimeUs = satellite::readLE32(p + 14);
    return r;
}

inline SessionModeMessage decodeSessionModeMessage(const uint8_t* p) {
    SessionModeMessage m;
    m.mode = p[0];
    m.reason = p[1];
    m.flags = satellite::readBE16(p + 2);
    m.screenEpoch = satellite::readBE32(p + 4);
    return m;
}

// MSG_SESSION_CLOSE reason byte.
inline const uint8_t CLOSE_REASON_SHUTDOWN = 0;
inline const uint8_t CLOSE_REASON_KICKED = 1;
inline const uint8_t CLOSE_REASON_REPLACED = 2;
inline const uint8_t CLOSE_REASON_UNPAIRED = 3;

inline const char* closeReasonName(uint8_t reason) {
    switch (reason) {
    case CLOSE_REASON_SHUTDOWN:
        return "shutdown";
    case CLOSE_REASON_KICKED:
        return "kicked";
    case CLOSE_REASON_REPLACED:
        return "replaced";
    case CLOSE_REASON_UNPAIRED:
        return "unpaired";
    default: // an unknown reason reads as an orderly close
        return "shutdown";
    }
}

// Controller capability bits, carried in ControllerDescriptor::caps. Every cap
// reads as best-effort.
inline const uint16_t CAP_ANALOG_TRIGGERS = 0x0001; // analog L/R triggers
inline const uint16_t CAP_RUMBLE = 0x0002;          // accepts the MSG_RUMBLE return path
inline const uint16_t CAP_MOTION = 0x0004;          // streams MSG_MOTION IMU data
inline const uint16_t CAP_LIGHTBAR = 0x0008;        // accepts the MSG_LIGHTBAR return path
inline const uint16_t CAP_TRIGGER_EFFECTS = 0x0010; // accepts the MSG_TRIGGER_EFFECTS return path
inline const uint16_t CAP_PLAYER_LEDS = 0x0020;     // accepts the MSG_PLAYER_LEDS return path
// Audio caps advertise the CLIENT's actuator/source, same rule as the feedback
// caps. CAP_MIC also gates the MSG_MIC_LED return path (see MSG_MIC_LED).
inline const uint16_t CAP_MIC = 0x0040;     // sources MSG_MIC_AUDIO (and takes MSG_MIC_LED)
inline const uint16_t CAP_SPEAKER = 0x0080; // accepts the MSG_SPEAKER_AUDIO return path
// Advertised only by a client that renders the haptic WAVEFORM (a DualSense
// on USB with its audio function reachable). A client that would only ever
// reduce it to motor strength leaves this off and lets the host do that.
inline const uint16_t CAP_HAPTIC_AUDIO = 0x0100; // accepts the MSG_HAPTIC_AUDIO return path
// A claim, not a receive gate (like CAP_MOTION): the word is read by length.
inline const uint16_t CAP_EXTENDED_BUTTONS = 0x0200; // sources the INPUT extended-buttons word

// Wire form is the lowercase string (protocol constant, never localized).
inline const uint8_t APPLY_OK = 0;
inline const uint8_t APPLY_ERR_NO_SLOTS = 1;
inline const uint8_t APPLY_ERR_PLUGIN_FAIL = 2;
inline const uint8_t APPLY_ERR_REPLUG_FAIL = 3;
inline const uint8_t APPLY_ERR_BACKEND_UNAVAIL = 4;
inline const uint8_t APPLY_ERR_INVALID_TYPE = 5;
inline const uint8_t APPLY_ERR_INVALID_INDEX = 6;

inline const char* applyResultName(uint8_t code) {
    switch (code) {
    case APPLY_OK:
        return "ok";
    case APPLY_ERR_NO_SLOTS:
        return "noSlots";
    case APPLY_ERR_PLUGIN_FAIL:
        return "pluginFailed";
    case APPLY_ERR_REPLUG_FAIL:
        return "replugFailed";
    case APPLY_ERR_BACKEND_UNAVAIL:
        return "backendUnavailable";
    case APPLY_ERR_INVALID_TYPE:
        return "invalidType";
    case APPLY_ERR_INVALID_INDEX:
        return "invalidIndex";
    default: // an unknown code reads as a failed plug
        return "pluginFailed";
    }
}

// Wire format sizes
inline const int HEADER_SIZE = 8;       // token(4) + counter(4)
inline const int INNER_HEADER_SIZE = 4; // type(2) + length(2)
inline const int AUTH_TAG_SIZE = 16;    // Poly1305
inline const int CRYPTO_KEY_SIZE = 32;
// A pairing or session key, with its size in the type.
using CryptoKey = std::array<uint8_t, CRYPTO_KEY_SIZE>;
inline const int CRYPTO_NONCE_SIZE = 12;
inline const int SESSION_SALT_SIZE = 8;     // HKDF salt minted per session PUT (v1..v6)
inline const int SESSION_SALT_SIZE_V7 = 32; // HKDF salt minted per session PUT (protocol >= 7)

// Datagram ceiling for the encrypted data plane, both directions. 1500 is the
// usual Ethernet MTU, so a full-size packet crosses a LAN without fragmenting
// (a fragmented audio frame would be an all-or-nothing loss anyway). Overhead
// is header(8) + Poly1305 tag(16); what is left carries type(2) + length(2) +
// payload. Audio is what needed the room: one 20 ms Opus packet is ~80 bytes
// (mic, 32 kbps) to ~240 bytes (speaker, 96 kbps), so the ceiling is an order
// of magnitude clear of the steady state and absorbs a VBR spike instead of
// truncating one. Senders MUST keep an inner message inside it; receivers
// silently drop anything larger (a truncated read fails the AEAD anyway).
inline const int UDP_DATAGRAM_MAX_BYTES = 1500;
inline const int MAX_INNER_MESSAGE_BYTES = UDP_DATAGRAM_MAX_BYTES - HEADER_SIZE - AUTH_TAG_SIZE;
inline const int MAX_INNER_PAYLOAD_BYTES = MAX_INNER_MESSAGE_BYTES - INNER_HEADER_SIZE;

// Nonce direction byte (nonce[0]) so the two directions of one session key can
// never share a nonce. See docs/contract.md.
inline const uint8_t CRYPTO_DIR_CLIENT_TO_SERVER = 0x00;
inline const uint8_t CRYPTO_DIR_SERVER_TO_CLIENT = 0x01;

// Timeouts & limits
inline const int HEARTBEAT_INTERVAL_SEC = 2;
inline const int HEARTBEAT_MISS_MAX = 5;
inline const int MAX_CONTROLLERS_PER_CONN = 16;
inline const int MAX_BACKEND_CONTROLLERS = 16;
inline const int MAX_SESSIONS = 32;

// A fresh/rotated session counts the REST upsert as provisional liveness for
// this long, so a half-open session (UDP blocked one way) surfaces on the
// client instead of flapping through the reaper.
inline const int REST_LIVENESS_GRACE_SEC = 15;

inline const int POINTER_REFUSAL_LOG_INTERVAL_SEC = 10;
inline const int POINTER_REFUSED_RESEND_INTERVAL_SEC = 2;

// Catalog ids (GET /api/catalog) and descriptor `type` values. Adding a type =
// new id + catalog entry; clients render unknown ids from catalog strings.
inline const uint8_t CONTROLLER_TYPE_XBOX = 0;
inline const uint8_t CONTROLLER_TYPE_PLAYSTATION = 1; // DualShock 4
inline const uint8_t CONTROLLER_TYPE_DUALSENSE = 2;
inline const uint8_t CONTROLLER_TYPE_SWITCHPRO = 3;
inline const uint8_t CONTROLLER_TYPE_DUALSENSE_EDGE = 4;
inline const uint8_t CONTROLLER_TYPE_COUNT = 5;

inline const char* controllerTypeName(uint8_t type) {
    switch (type) {
    case CONTROLLER_TYPE_XBOX:
        return "xbox";
    case CONTROLLER_TYPE_PLAYSTATION:
        return "playstation";
    case CONTROLLER_TYPE_DUALSENSE:
        return "dualsense";
    case CONTROLLER_TYPE_SWITCHPRO:
        return "switchpro";
    case CONTROLLER_TYPE_DUALSENSE_EDGE:
        return "dualsenseedge";
    default:
        return "xbox";
    }
}

// Catalog slug vocabulary (catalogImageSlugs) diverges from the wire names above;
// dualsense/switchpro/dualsenseedge coincide by accident, not contract.
inline const char* controllerTypeCatalogSlug(uint8_t type) {
    switch (type) {
    case CONTROLLER_TYPE_XBOX:
        return "xbox360";
    case CONTROLLER_TYPE_PLAYSTATION:
        return "ds4";
    case CONTROLLER_TYPE_DUALSENSE:
        return "dualsense";
    case CONTROLLER_TYPE_SWITCHPRO:
        return "switchpro";
    case CONTROLLER_TYPE_DUALSENSE_EDGE:
        return "dualsenseedge";
    default:
        return "xbox360";
    }
}

inline const char* controllerTypeLabel(uint8_t type) {
    switch (type) {
    case CONTROLLER_TYPE_XBOX:
        return "Xbox";
    case CONTROLLER_TYPE_PLAYSTATION:
        return "PlayStation";
    case CONTROLLER_TYPE_DUALSENSE:
        return "DualSense";
    case CONTROLLER_TYPE_SWITCHPRO:
        return "Switch Pro";
    case CONTROLLER_TYPE_DUALSENSE_EDGE:
        return "DualSense Edge";
    default:
        return "Xbox";
    }
}

// Materialization identity (VID/PID + HID family). Drives plug/submit selection
// and the replug-on-identity-change gate; crossing identities needs a fresh
// virtual device. Separate from the feature predicates below.
enum class GamepadIdentity : uint8_t {
    Xbox = 0,
    DS4 = 1,
    DualSense = 2,
    SwitchPro = 3,
    DualSenseEdge = 4
};

inline GamepadIdentity controllerIdentity(uint8_t type) {
    switch (type) {
    case CONTROLLER_TYPE_PLAYSTATION:
        return GamepadIdentity::DS4;
    case CONTROLLER_TYPE_DUALSENSE:
        return GamepadIdentity::DualSense;
    case CONTROLLER_TYPE_SWITCHPRO:
        return GamepadIdentity::SwitchPro;
    case CONTROLLER_TYPE_DUALSENSE_EDGE:
        return GamepadIdentity::DualSenseEdge;
    default:
        return GamepadIdentity::Xbox;
    }
}

// Feature surfaces, independent of identity: Switch Pro has an IMU but no
// touchpad; Xbox has neither.
inline bool controllerTypeHasMotion(uint8_t type) {
    return type == CONTROLLER_TYPE_PLAYSTATION || type == CONTROLLER_TYPE_DUALSENSE ||
           type == CONTROLLER_TYPE_SWITCHPRO || type == CONTROLLER_TYPE_DUALSENSE_EDGE;
}

inline bool controllerTypeHasTouchpad(uint8_t type) {
    return type == CONTROLLER_TYPE_PLAYSTATION || type == CONTROLLER_TYPE_DUALSENSE ||
           type == CONTROLLER_TYPE_DUALSENSE_EDGE;
}

// The one free bit in the XINPUT-shaped wButtons word: XINPUT defines every
// other value (0x0400 is XUSB's Guide, see the identity encoders), so 0x0800 is
// all the room the word has left. It carries the DualSense mic-mute button.
// ONLY the DualSense identity consumes it (that is the sole emulated pad with a
// mute button); every other identity ignores the bit rather than mapping it
// onto something it happens to have free.
inline const uint16_t WBUTTON_MIC_MUTE = 0x0800;

// Binary-compatible with XUSB_REPORT / XINPUT_GAMEPAD.
struct GamepadReport {
    uint16_t wButtons = 0;
    uint8_t bLeftTrigger = 0;
    uint8_t bRightTrigger = 0;
    int16_t sThumbLX = 0;
    int16_t sThumbLY = 0;
    int16_t sThumbRX = 0;
    int16_t sThumbRY = 0;
};
static_assert(sizeof(GamepadReport) == 12, "GamepadReport must be 12 bytes");

// The extended-buttons word (protocol 4): the buttons an XInput pad does not
// have, in SDL's vocabulary. Levels, like wButtons. The PS5 mic button is not
// misc1 here: it stays WBUTTON_MIC_MUTE.
inline const uint32_t EXT_BUTTON_RIGHT_PADDLE1 = 0x0001;
inline const uint32_t EXT_BUTTON_LEFT_PADDLE1 = 0x0002;
inline const uint32_t EXT_BUTTON_RIGHT_PADDLE2 = 0x0004;
inline const uint32_t EXT_BUTTON_LEFT_PADDLE2 = 0x0008;
inline const uint32_t EXT_BUTTON_MISC1 = 0x0010;
inline const uint32_t EXT_BUTTON_LEFT_PAD_CLICK = 0x0020;
inline const uint32_t EXT_BUTTON_RIGHT_PAD_CLICK = 0x0040;
inline const uint32_t EXT_BUTTON_LEFT_TRIGGER_CLICK = 0x0080;
inline const uint32_t EXT_BUTTON_RIGHT_TRIGGER_CLICK = 0x0100;
inline const uint32_t EXT_BUTTON_LEFT_STICK_TOUCH = 0x0200;
inline const uint32_t EXT_BUTTON_RIGHT_STICK_TOUCH = 0x0400;
inline const uint32_t EXT_BUTTON_LEFT_GRIP_TOUCH = 0x0800;
inline const uint32_t EXT_BUTTON_RIGHT_GRIP_TOUCH = 0x1000;
inline const uint32_t EXT_BUTTON_PADDLES = EXT_BUTTON_RIGHT_PADDLE1 | EXT_BUTTON_LEFT_PADDLE1 |
                                           EXT_BUTTON_RIGHT_PADDLE2 | EXT_BUTTON_LEFT_PADDLE2;

// The wire names of the extended buttons (protocol constants, never
// localized), in bit order.
struct ExtButtonName {
    const char* name;
    uint32_t bit;
};
inline constexpr ExtButtonName EXT_BUTTON_NAMES[] = {
    {"rightPaddle1", EXT_BUTTON_RIGHT_PADDLE1},
    {"leftPaddle1", EXT_BUTTON_LEFT_PADDLE1},
    {"rightPaddle2", EXT_BUTTON_RIGHT_PADDLE2},
    {"leftPaddle2", EXT_BUTTON_LEFT_PADDLE2},
    {"misc1", EXT_BUTTON_MISC1},
    {"leftPadClick", EXT_BUTTON_LEFT_PAD_CLICK},
    {"rightPadClick", EXT_BUTTON_RIGHT_PAD_CLICK},
    {"leftTriggerClick", EXT_BUTTON_LEFT_TRIGGER_CLICK},
    {"rightTriggerClick", EXT_BUTTON_RIGHT_TRIGGER_CLICK},
    {"leftStickTouch", EXT_BUTTON_LEFT_STICK_TOUCH},
    {"rightStickTouch", EXT_BUTTON_RIGHT_STICK_TOUCH},
    {"leftGripTouch", EXT_BUTTON_LEFT_GRIP_TOUCH},
    {"rightGripTouch", EXT_BUTTON_RIGHT_GRIP_TOUCH},
};

// MSG_GAMEPAD_DATA payload length after the 1-byte ctrlIdx: the report, and
// from protocol 4 the extended-buttons word (u32 LE) after it. The receiver
// decodes by length, so a 13..16-byte frame reads as no extended buttons and
// both generations land in the same InputReport.
inline const int INPUT_WIRE_PAYLOAD_BYTES_V1 = 12;
inline const int INPUT_WIRE_PAYLOAD_BYTES_V4 = 16;

struct InputReport {
    GamepadReport pad{};
    uint32_t extButtons = 0;
};

// `p` holds the `len` bytes after ctrlIdx, len >= INPUT_WIRE_PAYLOAD_BYTES_V1.
inline InputReport decodeInputReport(const uint8_t* p, size_t len) {
    InputReport r;
    std::memcpy(&r.pad, p, sizeof(GamepadReport));
    const bool carriesWord = len >= static_cast<size_t>(INPUT_WIRE_PAYLOAD_BYTES_V4);
    r.extButtons = carriesWord ? satellite::readLE32(p + INPUT_WIRE_PAYLOAD_BYTES_V1) : 0;
    return r;
}

// Rumble (game to controller, return path). Magnitudes are u16 to match
// XINPUT_VIBRATION scale (0..65535); on Linux uinput these map to FF_RUMBLE
// strong/weak verbatim. Motor only; the lightbar is MSG_LIGHTBAR.
struct RumbleReport {
    uint16_t strongMagnitude = 0; // low-frequency / large motor
    uint16_t weakMagnitude = 0;   // high-frequency / small motor
    uint16_t durationMs = 0;      // 0 = continuous (until next packet)
};

// Rumble on the wire is a command with a lifetime: the client runs the motors
// at the given level for durMs, then stops. The satellite is the only party
// that knows whether the game still wants the level (it keeps writing it) or
// has stopped (it wrote zeros, or its haptic stream ended), so the satellite
// owns the motor's state: a held HID level is re-sent every
// RUMBLE_REFRESH_MS, well inside the duration, and a stop is sent the moment
// the source goes away. durMs is the client's safety net against a dead or
// partitioned host, never the mechanism that ends a held rumble.
inline const uint16_t RUMBLE_WIRE_DURATION_MS = 500;
inline const int RUMBLE_REFRESH_MS = 200;
// The maintenance thread's tick (net/receiver.cpp), half the refresh so a held
// level is re-sent within one refresh of falling due.
inline const int MAINTENANCE_TICK_MS = RUMBLE_REFRESH_MS / 2;

// DualSense adaptive-trigger effect blocks (game to controller, return path).
// Each block is the raw 11-byte DS5 output-report field: mode byte + 10 param
// bytes, forwarded verbatim (the mode vocabulary is DualSense firmware's, not
// ours). Wire order is left then right; the DS5 output report stores right
// first (offset 10) and left second (offset 21).
inline const int TRIGGER_EFFECT_BLOCK_BYTES = 11;

struct TriggerEffectsReport {
    uint8_t left[TRIGGER_EFFECT_BLOCK_BYTES] = {};
    uint8_t right[TRIGGER_EFFECT_BLOCK_BYTES] = {};

    bool operator==(const TriggerEffectsReport& o) const {
        return std::memcmp(left, o.left, TRIGGER_EFFECT_BLOCK_BYTES) == 0 &&
               std::memcmp(right, o.right, TRIGGER_EFFECT_BLOCK_BYTES) == 0;
    }
    bool operator!=(const TriggerEffectsReport& o) const { return !(*this == o); }
};

// MSG_TRIGGER_EFFECTS payload length after the 1-byte ctrlIdx.
inline const int TRIGGER_EFFECTS_WIRE_PAYLOAD_BYTES = 2 * TRIGGER_EFFECT_BLOCK_BYTES;

// Player-indicator LED bitmask: bit 0 = leftmost LED. DualSense has 5 LEDs
// (bits 0..4), Switch Pro 4 (bits 0..3); senders mask to their hardware.
inline const int PLAYER_LEDS_WIRE_PAYLOAD_BYTES = 1;

// Controller audio wire format (MSG_MIC_AUDIO / MSG_SPEAKER_AUDIO). Fixed on
// the wire, never negotiated: Opus runs at 48 kHz internally regardless, so
// pinning the rate costs nothing and spares the CLIENT a resampler. One wire
// frame is exactly one 20 ms Opus packet. The emulated pad's own USB-audio
// endpoints do not share that cadence or, on the DualShock 4 v2 persona, that
// rate (its isochronous service interval is 1 ms, and its audio function runs
// 32 kHz out / 16 kHz in), so the HIDMaestro backend re-windows and rate-
// converts on the host side; see platform/windows/hidmaestro_audio_wire.h.
inline const int AUDIO_SAMPLE_RATE_HZ = 48000;
inline const int AUDIO_FRAME_MS = 20;
inline const int AUDIO_FRAME_SAMPLES = AUDIO_SAMPLE_RATE_HZ / 1000 * AUDIO_FRAME_MS; // 960 per ch
// Mic is the pad's headset microphone (mono); speaker is channels 1/2 of the
// DualSense 4-channel OUT stream, i.e. the pad speaker / headset jack (stereo);
// haptics are channels 3/4 of that same stream, the left and right voice-coil
// actuators, carried as their own stereo stream so a client that plays one
// but not the other never pays for both.
inline const int AUDIO_MIC_CHANNELS = 1;
inline const int AUDIO_SPEAKER_CHANNELS = 2;
inline const int AUDIO_HAPTIC_CHANNELS = 2;

// Exact zero, not a threshold. Windows renders digital zeros into the pad's
// endpoint whenever nothing is playing to it, which is the case worth not
// paying 96 kbps for; anything a listener could actually hear must go out
// untouched, so this deliberately refuses to guess at "quiet enough".
inline bool isDigitalSilence(const int16_t* pcm, size_t sampleCount) {
    if (pcm == nullptr) return false;
    for (size_t i = 0; i < sampleCount; i++) {
        if (pcm[i] != 0) return false;
    }
    return true;
}

// Both audio messages: ctrlIdx(1) + seq(u16 BE) ahead of the Opus bytes.
inline const int AUDIO_WIRE_HEADER_BYTES = 3;
// Smallest frame worth dispatching: the header plus at least one Opus byte.
// (A 1-byte Opus packet is legal: it is a valid DTX/silence frame.)
inline const int AUDIO_WIRE_MIN_PAYLOAD_BYTES = AUDIO_WIRE_HEADER_BYTES + 1;

// The fixed header both audio messages carry ahead of their Opus bytes.
struct AudioFrameHeader {
    uint8_t ctrlIdx = 0;
    uint16_t seq = 0;
};

// Explicit shifts (not a struct memcpy) keep the wire byte-order-independent,
// same as the motion/touchpad decoders below. `p` must have at least
// AUDIO_WIRE_HEADER_BYTES readable; callers guard on that first.
inline AudioFrameHeader decodeAudioFrameHeader(const uint8_t* p) {
    AudioFrameHeader h;
    h.ctrlIdx = p[0];
    h.seq = satellite::readBE16(p + 1);
    return h;
}

inline void encodeAudioFrameHeader(uint8_t* p, uint8_t ctrlIdx, uint16_t seq) {
    p[0] = ctrlIdx;
    satellite::writeBE16(p + 1, seq);
}

// Server-side sanity ceiling, per controller. Nominal is 1000/AUDIO_FRAME_MS =
// 50 packets/s; 75 leaves a jittery client room to flush a queued frame or two
// without letting a hostile one run the decoder as a CPU faucet.
inline const int MIC_AUDIO_MAX_PACKETS_PER_SEC = 75;

// MSG_MIC_LED state byte. Pulse is the DualSense's own breathing pattern, which
// the pad renders itself; the satellite only forwards which mode the game asked
// for. Anything else is malformed and dropped rather than guessed at.
inline const uint8_t MIC_LED_STATE_OFF = 0;
inline const uint8_t MIC_LED_STATE_ON = 1;
inline const uint8_t MIC_LED_STATE_PULSE = 2;
inline const uint8_t MIC_LED_STATE_COUNT = 3;
inline const int MIC_LED_WIRE_PAYLOAD_BYTES = 1;

// Why a mic frame was dropped, recorded once per session per cause (see
// RxSession::micDropLogged). Bookkeeping, not a wire value: at 50 frames/s a
// misconfigured client would otherwise turn one mistake into a log flood, and
// silence would leave nothing to diagnose it with.
inline const uint8_t MIC_DROP_LOG_NO_CONTROLLER = 0x01;
inline const uint8_t MIC_DROP_LOG_NO_CAP = 0x02;
inline const uint8_t MIC_DROP_LOG_RATE_LIMIT = 0x04;
inline const uint8_t MIC_DROP_LOG_HOST_DISABLED = 0x08;
// Not a rejection: the frame passed every gate and decoded, but the emulated
// pad on this backend has no microphone endpoint to play it into.
inline const uint8_t MIC_DROP_LOG_NO_SINK = 0x10;

struct AudioStreamCounts {
    uint64_t micAccepted = 0;
    uint64_t micDropped = 0;
    uint64_t micLate = 0;
    uint64_t micDecoded = 0;
    uint64_t micFecRecovered = 0;
    uint64_t micConcealed = 0;
    uint64_t speakerSent = 0;
    uint64_t speakerSilenceSuppressed = 0;
    uint64_t speakerEncodeFailed = 0;
    uint64_t speakerLockContended = 0;
    uint64_t hapticSent = 0;
    uint64_t hapticSilenceSuppressed = 0;
    uint64_t hapticEncodeFailed = 0;
    uint64_t hapticLockContended = 0;
    // Frames reduced to MSG_RUMBLE for a client without CAP_HAPTIC_AUDIO.
    uint64_t hapticReducedToRumble = 0;
};

struct PointerCounts {
    uint64_t injected = 0;
    uint64_t refused = 0;
};

// Motion report (sender to satellite, gyro + accel). Fixed full-scale wire
// convention so no downstream renormalisation:
//   gyro  +/-2000 deg/s: int16 LSB = 2000/32767 deg/s
//   accel +/-4 g: int16 LSB = 4/32767 g
// Axis frame right-handed, +X right, +Y up, +Z toward player (DualSense IMU
// convention after the manufacturer rotation). Senders MUST apply that matrix;
// receivers do not rotate. timestampDeltaUs = us since the previous MOTION
// packet for the same controller (first packet 0; u32 spans ~71 min).
inline const float MOTION_GYRO_SCALE_DEG_S = 2000.0f / 32767.0f;
inline const float MOTION_ACCEL_SCALE_G = 4.0f / 32767.0f;

struct MotionReport {
    int16_t gyroX = 0;
    int16_t gyroY = 0;
    int16_t gyroZ = 0;
    int16_t accelX = 0;
    int16_t accelY = 0;
    int16_t accelZ = 0;
    uint32_t timestampDeltaUs = 0;
};
static_assert(sizeof(MotionReport) == 16, "MotionReport must be 16 bytes on the wire");

// MSG_MOTION payload length after the 1-byte ctrlIdx: 6×int16 + uint32.
inline const int MOTION_WIRE_PAYLOAD_BYTES = 16;

// Decode the 16 little-endian wire bytes after ctrlIdx. Explicit shifts keep
// decoding byte-order-independent. See docs/contract.md.
inline MotionReport decodeMotionReport(const uint8_t* p) {
    MotionReport r;
    r.gyroX = satellite::readLE16s(p + 0);
    r.gyroY = satellite::readLE16s(p + 2);
    r.gyroZ = satellite::readLE16s(p + 4);
    r.accelX = satellite::readLE16s(p + 6);
    r.accelY = satellite::readLE16s(p + 8);
    r.accelZ = satellite::readLE16s(p + 10);
    r.timestampDeltaUs = satellite::readLE32(p + 12);
    return r;
}

// Battery report (sender to satellite). level 0..100; 0xFF = sender can't read
// the level (some BT pads report state only).
inline const uint8_t BATTERY_LEVEL_UNKNOWN = 0xFF;
inline const uint8_t BATTERY_STATUS_UNKNOWN = 0;
inline const uint8_t BATTERY_STATUS_DISCHARGING = 1;
inline const uint8_t BATTERY_STATUS_CHARGING = 2;
inline const uint8_t BATTERY_STATUS_FULL = 3;
inline const uint8_t BATTERY_STATUS_WIRED = 4; // No battery, AC powered
inline const uint8_t BATTERY_STATUS_COUNT = 5;
inline const int BATTERY_REPORT_INTERVAL_SEC = 30;

struct BatteryReport {
    uint8_t level = BATTERY_LEVEL_UNKNOWN;
    uint8_t status = BATTERY_STATUS_UNKNOWN;
};

// Touchpad report (sender to satellite). Max 2 fingers. Coordinates are
// normalized int16 (-32768..32767), resolution-independent; the receiver maps to
// its device's space. Each finger's trackingId lets the receiver correlate a
// finger across frames when one lifts and another keeps contact (monotonic per
// controller, wraps). buttonPressed is the clicky-pad button.
struct TouchpadFinger {
    bool active = false;
    uint8_t trackingId = 0;
    int16_t x = 0;
    int16_t y = 0;
};

struct TouchpadReport {
    TouchpadFinger finger0{};
    TouchpadFinger finger1{};
    bool buttonPressed = false;
    bool rightPressed = false;
    bool middlePressed = false;
    // Sender-side sample timestamp (uptime ms). Mouse-mode time-scales by
    // (curr - prev) so the late first MOVE after touch-down doesn't jump.
    // Resends carry the SAME value; the receiver treats dt == 0 as a duplicate
    // unless Protocol 7 microsecond eventTimeUs advances.
    uint32_t eventTimeMs = 0;
    // Vertical wheel, signed, 120 per notch. An event, not state: resends carry 0.
    int16_t scrollV = 0;
    // Protocol 7 additive fields (default 0 for v1..v6): horizontal wheel and
    // microsecond monotonic timestamp for > 1 kHz (2-8 kHz) polling rates.
    int16_t scrollH = 0;
    uint32_t eventTimeUs = 0;
};

// Wire layouts for the MSG_TOUCHPAD inner payload (after the 1-byte ctrlIdx).
// v1 (16 bytes total):
//   flags(1): bit0=finger0_active, bit1=finger1_active, bit2=button_pressed
//   finger0_trackingId(1) + finger0_x(2 LE) + finger0_y(2 LE)
//   finger1_trackingId(1) + finger1_x(2 LE) + finger1_y(2 LE)
//   eventTimeMs(4 LE)
// v2 pointer frame (19 bytes total):
//   fingerFlags(1): bit0=finger0_active, bit1=finger1_active
//   buttons(1): bit0=left/click, bit1=right, bit2=middle
//   finger0_trackingId(1) + finger0_x(2 LE) + finger0_y(2 LE)
//   finger1_trackingId(1) + finger1_x(2 LE) + finger1_y(2 LE)
//   eventTimeMs(4 LE)
//   scrollV(2 LE)
// The lengths differ, so the receiver decodes by length and both protocol
// generations land in the same TouchpadReport (v1 leaves the v2-only fields 0).
inline const int TOUCHPAD_WIRE_PAYLOAD_BYTES_V1 = 15;
inline const int TOUCHPAD_WIRE_PAYLOAD_BYTES_V2 = 18;
inline const int TOUCHPAD_WIRE_PAYLOAD_BYTES_V7 = 24;

inline TouchpadReport decodeTouchpadReportV1(const uint8_t* p) {
    TouchpadReport r;
    const uint8_t flags = p[0];
    r.finger0.active = satellite::bits::anySet(flags, 0x01U);
    r.finger1.active = satellite::bits::anySet(flags, 0x02U);
    r.buttonPressed = satellite::bits::anySet(flags, 0x04U);
    r.finger0.trackingId = p[1];
    r.finger0.x = satellite::readLE16s(p + 2);
    r.finger0.y = satellite::readLE16s(p + 4);
    r.finger1.trackingId = p[6];
    r.finger1.x = satellite::readLE16s(p + 7);
    r.finger1.y = satellite::readLE16s(p + 9);
    r.eventTimeMs = satellite::readLE32(p + 11);
    return r;
}

inline TouchpadReport decodeTouchpadReportV2(const uint8_t* p) {
    TouchpadReport r;
    const uint8_t fingers = p[0];
    r.finger0.active = satellite::bits::anySet(fingers, 0x01U);
    r.finger1.active = satellite::bits::anySet(fingers, 0x02U);
    const uint8_t buttons = p[1];
    r.buttonPressed = satellite::bits::anySet(buttons, 0x01U);
    r.rightPressed = satellite::bits::anySet(buttons, 0x02U);
    r.middlePressed = satellite::bits::anySet(buttons, 0x04U);
    r.finger0.trackingId = p[2];
    r.finger0.x = satellite::readLE16s(p + 3);
    r.finger0.y = satellite::readLE16s(p + 5);
    r.finger1.trackingId = p[7];
    r.finger1.x = satellite::readLE16s(p + 8);
    r.finger1.y = satellite::readLE16s(p + 10);
    r.eventTimeMs = satellite::readLE32(p + 12);
    r.scrollV = satellite::readLE16s(p + 16);
    return r;
}

inline TouchpadReport decodeTouchpadReportV7(const uint8_t* p) {
    TouchpadReport r = decodeTouchpadReportV2(p);
    r.scrollH = satellite::readLE16s(p + 18);
    r.eventTimeUs = satellite::readLE32(p + 20);
    return r;
}

// Touchpad routing modes (per-controller, client-owned via the descriptor;
// "mouse" additionally requires the session's mouseControl grant).
//   DS4:   feed into the virtual DS4 touchpad; Xbox pads drop it.
//   MOUSE: finger 0 drives the host cursor, clicky button is mouse button 1.
//   OFF:   ignore (still cached for the web UI).
inline const uint8_t TOUCHPAD_MODE_DS4 = 0;
inline const uint8_t TOUCHPAD_MODE_MOUSE = 1;
inline const uint8_t TOUCHPAD_MODE_OFF = 2;
inline const uint8_t TOUCHPAD_MODE_COUNT = 3;

// Host pixels per wire-coordinate unit. The pad spans 65535 units/axis, so a
// full-width swipe travels ~2750 px. A sub-pixel remainder is carried so slow
// drags don't truncate to zero.
inline const float TOUCHPAD_MOUSE_SENSITIVITY = 0.042f;

// Sample spacing the sensitivity was tuned at (dish resend cadence). Delta
// scales by REFERENCE_MS/dt so velocity is dt-independent.
inline const int TOUCHPAD_MOUSE_REFERENCE_MS = 4;

// Above this dt assume a pause/stall: re-anchor rather than let the scale to 0
// produce a huge dx next sample.
inline const int TOUCHPAD_MOUSE_MAX_GAP_MS = 100;

// Wire/UI name (protocol constant, never localized). The inverse mapping lives
// in the descriptor parser, which defaults unknowns to OFF.
// The wire names of the touchpad modes, read by both directions of the JSON
// so the two cannot drift.
struct TouchpadModeName {
    const char* name;
    uint8_t mode;
};
inline constexpr TouchpadModeName TOUCHPAD_MODE_NAMES[] = {
    {"ds4", TOUCHPAD_MODE_DS4},
    {"mouse", TOUCHPAD_MODE_MOUSE},
    {"off", TOUCHPAD_MODE_OFF},
};

// An unknown value reads as the default mode.
inline const char* touchpadModeName(uint8_t mode) {
    for (const auto& entry : TOUCHPAD_MODE_NAMES) {
        if (entry.mode == mode) return entry.name;
    }
    return "ds4";
}

// An unknown or absent name is off: a descriptor asks for a touchpad, it does
// not get one by default.
inline uint8_t touchpadModeFromName(const std::string& name) {
    for (const auto& entry : TOUCHPAD_MODE_NAMES) {
        if (name == entry.name) return entry.mode;
    }
    return TOUCHPAD_MODE_OFF;
}

inline const char* batteryStatusName(uint8_t status) {
    switch (status) {
    case BATTERY_STATUS_DISCHARGING:
        return "discharging";
    case BATTERY_STATUS_CHARGING:
        return "charging";
    case BATTERY_STATUS_FULL:
        return "full";
    case BATTERY_STATUS_WIRED:
        return "wired";
    default:
        return "unknown";
    }
}

// Declarative per-controller desired state, parsed from the session/controller
// PUT body. Always sent WHOLE by the client; the server converges. See
// docs/contract.md.
struct ControllerDescriptor {
    uint8_t ctrlIdx = 0;
    uint8_t type = CONTROLLER_TYPE_XBOX; // catalog id (wire enum value)
    uint16_t caps = 0;                   // CAP_* word
    uint8_t touchpadMode = TOUCHPAD_MODE_OFF;
    std::string preferredBackend;
};

// Per-controller apply outcome returned in the PUT response body.
struct ControllerApplyResult {
    uint8_t ctrlIdx = 0;
    uint8_t result = APPLY_OK; // APPLY_*
    // Type in force after the converge (== descriptor type on success; the
    // previous type after a failed replug left the old pad untouched).
    uint8_t appliedType = CONTROLLER_TYPE_XBOX;
    bool motionSinkSupportedForType = false;
    bool motionBackendOk = false;
    std::string backendId;
};

// The kinds of output report a game writes that the backend hands to
// SessionService, as the dashboard's "Last from game" names them.
enum class GameOutputKind : uint8_t { None, Rumble, Lightbar, TriggerEffects, PlayerLeds, MicLed };

struct GameOutputName {
    GameOutputKind kind;
    const char* name;
};

inline constexpr GameOutputName GAME_OUTPUT_NAMES[] = {
    {GameOutputKind::None, ""},
    {GameOutputKind::Rumble, "rumble"},
    {GameOutputKind::Lightbar, "lightbar"},
    {GameOutputKind::TriggerEffects, "triggerEffects"},
    {GameOutputKind::PlayerLeds, "playerLeds"},
    {GameOutputKind::MicLed, "micLed"},
};

inline const char* gameOutputName(GameOutputKind kind) {
    for (const GameOutputName& n : GAME_OUTPUT_NAMES) {
        if (n.kind == kind) return n.name;
    }
    return "";
}

// The receive thread counts a pad's input frames per serial and nothing else;
// the maintenance tick turns the count into a rate once a second.
struct InputActivity {
    // The serial's count when this pad was plugged: frames are counted from it.
    uint64_t baseline = 0;
    uint64_t sampled = 0;
    int64_t sampledAtMs = 0;
    uint32_t rateHz = 0;
    // The first sample that saw the count move, so to within a sample period.
    int64_t lastAtMs = 0;
};

struct OutputLane {
    uint64_t count = 0;
    int64_t atMs = 0;
};

// Every output report the game wrote, coalesced or not, with or without the
// cap, and the last value of each lane.
struct GameOutputRecord {
    OutputLane rumble;
    uint16_t rumbleStrong = 0;
    uint16_t rumbleWeak = 0;
    OutputLane lightbar;
    uint8_t lightbarR = 0;
    uint8_t lightbarG = 0;
    uint8_t lightbarB = 0;
    OutputLane triggerEffects;
    TriggerEffectsReport triggers{};
    OutputLane playerLeds;
    uint8_t playerLedsMask = 0;
    OutputLane micLed;
    uint8_t micLedState = MIC_LED_STATE_OFF;
};

struct Controller {
    uint8_t index = 0;     // 0-based index within the connection
    uint32_t serialNo = 0; // backend serial (1..16), 0 = not plugged
    bool active = false;
    uint8_t controllerType = CONTROLLER_TYPE_XBOX;
    GamepadIdentity identity =
        GamepadIdentity::Xbox; // hot-path cache of controllerIdentity(controllerType)
    uint16_t caps = 0;         // CAP_* word from the descriptor
    // MOUSE routing is gated on the connection's mouseControlGranted.
    uint8_t touchpadMode = TOUCHPAD_MODE_OFF;
    std::string preferredBackend;
    bool motionCapable() const { return (caps & CAP_MOTION) != 0; }
    bool lightbarCapable() const { return (caps & CAP_LIGHTBAR) != 0; }
    bool triggerEffectsCapable() const { return (caps & CAP_TRIGGER_EFFECTS) != 0; }
    bool playerLedsCapable() const { return (caps & CAP_PLAYER_LEDS) != 0; }
    bool micCapable() const { return (caps & CAP_MIC) != 0; }
    bool speakerCapable() const { return (caps & CAP_SPEAKER) != 0; }
    bool hapticAudioCapable() const { return (caps & CAP_HAPTIC_AUDIO) != 0; }
    bool rumbleCapable() const { return (caps & CAP_RUMBLE) != 0; }
    // Last rumble forwarded; coalesces identical back-to-back updates so a game
    // holding the motors steady doesn't blast the wire. What goes out is the
    // per-motor MAX of the two sources below, so neither cancels the other.
    // Coalescing is only sound while the client is still running the last
    // command, hence the expiry: past it an identical level must go out
    // again, because the client's motors have already stopped.
    RumbleReport lastRumble{};
    bool lastRumbleValid = false;
    std::chrono::steady_clock::time_point lastRumbleSentAt{};
    std::chrono::steady_clock::time_point lastRumbleExpiresAt{};
    // The game's HID motor bytes, as decoded by the backend.
    RumbleReport hidRumble{};
    // The haptic waveform reduced to motor strength, for a client that cannot
    // play the waveform itself. Expires: a stream that stops mid-buzz must not
    // leave its last level mixed into every later HID update.
    RumbleReport hapticRumble{};
    std::chrono::steady_clock::time_point hapticRumbleSentAt{};
    std::chrono::steady_clock::time_point hapticRumbleExpiresAt{};
    uint32_t plugGen = 0;
    uint32_t pointerStamp = 0;
    uint8_t lightbarR = 0;
    uint8_t lightbarG = 0;
    uint8_t lightbarB = 0;
    bool lastLightbarValid = false;
    // Last trigger-effect / player-LED state forwarded; same coalesce shape as
    // rumble so a game re-writing an unchanged report doesn't blast the wire.
    TriggerEffectsReport lastTriggerEffects{};
    bool lastTriggerEffectsValid = false;
    uint8_t playerLeds = 0;
    bool lastPlayerLedsValid = false;
    // Mic-mute LED last forwarded; same coalesce shape again.
    uint8_t micLedState = MIC_LED_STATE_OFF;
    bool lastMicLedValid = false;
    // The state lanes a Test burst holds (feedbackLaneBit), and when the hold
    // ends. While held, the game's writes fill the caches above unsent; the
    // maintenance tick then gives the caches back (bench rule 2).
    uint8_t testHeldLanes = 0;
    std::chrono::steady_clock::time_point testHoldEndsAt{};
    // The last output report the game wrote, coalesced or not, and when
    // (Unix milliseconds).
    GameOutputKind lastGameOutput = GameOutputKind::None;
    int64_t lastGameOutputAtMs = 0;
    // The type the client last asked for; differs from controllerType after a
    // failed replug left the old pad in place.
    uint8_t requestedType = CONTROLLER_TYPE_XBOX;
    // When this pad was plugged (Unix milliseconds): a log line naming its
    // serial is about this pad only from then on.
    int64_t pluggedAtMs = 0;
    InputActivity input;
    GameOutputRecord output;
};

// What this PC can capture and encode. `supported` is the static fact of the
// build and the platform, `available` whether it can run now. Each main passes
// the function that answers it.
struct HostMediaSupport {
    bool screenSupported = false;
    bool screenAvailable = false;
    bool soundSupported = false;
    bool soundAvailable = false;
    bool operator==(const HostMediaSupport&) const = default;
};

struct ScreenGrant {
    bool granted = false;
    const char* denyReason = ""; // HOST_FEATURE_DENY_*, empty when granted or never asked
};

struct HotSlot;

// Per paired client session. Keyed on deviceId and STABLE across reconnects: a
// re-PUT rotates token/salt/sessionKey in place, never tears the row down.
struct Connection {
    // Stable across reconnects ("conn_" + 8 hex), minted once per row.
    std::string connectionId;
    uint32_t token = 0; // rotates on every session PUT; UDP routes by it
    std::string deviceId;
    std::string deviceName;
    HotSlot* hot = nullptr;
    int slot = -1;
    uint32_t row = 0;
    std::string clientIP;
    // Per-session key = HKDF(pairingKey, sessionSalt, token), never the raw
    // pairing key, so counters restart at 1 with no cross-session nonce reuse.
    uint8_t sessionKey[CRYPTO_KEY_SIZE] = {};
    uint8_t sessionSalt[SESSION_SALT_SIZE_V7] = {};
    size_t sessionSaltLen = SESSION_SALT_SIZE;
    // Bumps on every applied-topology change; echoed in PUT/GET responses and
    // every heartbeat ack so the client can reconcile.
    uint16_t epoch = 0;
    std::chrono::steady_clock::time_point connectedAt;
    // REST-open provisional-liveness window; the reaper ignores the row until it
    // lapses (REST_LIVENESS_GRACE_SEC after each PUT).
    std::chrono::steady_clock::time_point graceUntil;
    std::array<Controller, MAX_CONTROLLERS_PER_CONN> controllers;
    int activeControllerCount = 0;
    // Server policy, returned in the PUT response. Streams for ungranted
    // features are dropped.
    bool mouseControlRequested = false;
    bool mouseControlGranted = false;
    bool keyboardControlRequested = false;
    bool keyboardControlGranted = false;
    bool clipboardRequested = false;
    bool clipboardGranted = false;
    // Protocol v8 per-stream input policy gates (mirrored into HotSlot::session
    // & HotSlot::activeDisplayKey). Defaults allow full granted input.
    bool inputInteractive = true;
    bool inputGamepad = true;
    uint32_t activeDisplayKey = 0;
    // Only ever set on a session settled at PROTOCOL_VERSION_SCREEN or later. The
    // grant follows the host's switch while the session lives.
    bool screenRequested = false;
    ScreenGrant screen;
    uint64_t screenGrant = 0; // its number, while the session holds it
    // The version this session settled on (the client's in-range offer). Echoed
    // in responses and surfaced to the dashboard so an old client is visibly
    // "works, but update for the full feature set".
    int protocolVersion = PROTOCOL_VERSION;
    bool stallLogged = false;
};

struct SessionEndpoint {
    uint32_t token = 0;
    uint8_t key[CRYPTO_KEY_SIZE] = {};
    HotSlot* slot = nullptr;
};

// Paired device trust role (v8 multi-stream governance). Existing devices
// upgraded from v7 default to Admin; newly paired 2nd+ devices default Guest.
enum class DeviceRole : uint8_t {
    Admin = 0,
    Guest = 1,
};

inline constexpr const char* deviceRoleName(DeviceRole role) noexcept {
    return role == DeviceRole::Admin ? "admin" : "guest";
}

inline DeviceRole parseDeviceRole(std::string_view text,
                                  DeviceRole fallback = DeviceRole::Admin) noexcept {
    if (text == "admin") return DeviceRole::Admin;
    if (text == "guest") return DeviceRole::Guest;
    return fallback;
}

// Paired device info (persisted).
struct PairedDevice {
    std::string id;
    std::string name;
    std::string lastIP;
    std::string pairedAt;
    std::string sharedKeyHex; // 64-char hex (32 bytes), the pairing key
    DeviceRole role = DeviceRole::Admin;
    std::string formFactor; // "phone"|"tablet"|"desktop"|"tv"|"handheld"
    std::string platform;   // "android"|"androidtv"|"ios"|"tvos"|"windows"|"linux"|"macos"
};

// "stable" = released vMAJOR.MINOR.PATCH only; "prerelease" also includes
// -rc/-beta tags. Anything else is treated as "stable".
inline const char* UPDATE_CHANNEL_STABLE = "stable";
inline const char* UPDATE_CHANNEL_PRERELEASE = "prerelease";

inline const int UPDATE_DEFAULT_CHECK_INTERVAL_HOURS = 24;

struct Config {
    int udpPort = DEFAULT_UDP_PORT;
    int webPort = DEFAULT_WEB_PORT;
    int discPort = DEFAULT_DISC_PORT;
    // Legacy UDP broadcast beacon, fallback for senders predating the mDNS
    // responder. Slated for removal in 2027. Absent in pre-1.6 configs = on.
    bool discoveryBroadcastEnabled = true;
    bool autoStart = false;
    std::vector<PairedDevice> pairedDevices;

    // OTA update preferences (see core/update_service.h).
    //   autoDownload: fetch in the background once discovered (still needs
    //                 confirm to install).
    //   autoInstall:  install immediately after an auto-download.
    //   lastSeenVersion: highest version seen since the last ack, so "remind me
    //                 later" doesn't re-pop the banner.
    //   skipVersion:  suppress notifications until something newer appears.
    std::string updateChannel = UPDATE_CHANNEL_STABLE;
    bool autoCheck = true;
    bool autoDownload = false;
    bool autoInstall = false;
    int updateCheckIntervalHours = UPDATE_DEFAULT_CHECK_INTERVAL_HOURS;
    int64_t lastCheckEpoch = 0;
    // Fetch newer controller database copies from dish.tinkernorth.com, on the
    // update check's cadence. Off means no request leaves the host.
    bool controllerDbUpdates = true;
    std::string lastSeenVersion;
    std::string skipVersion;
    std::string networkInterface;
    bool allowPublicNetwork = false;
    // Host-level mouse control gate. On by default; turning it off immediately
    // stops pointer injection on live sessions and denies new mouseControl
    // requests with HOST_FEATURE_DENY_DISABLED_BY_HOST ("disabledByHost").
    bool allowMouseControl = true;
    // Protocol 7 opt-in desktop input / clipboard / power / library / GameStream controls.
    bool allowKeyboardControl = false;
    bool allowClipboardSync = false;
    bool allowRemoteSleep = false;
    bool discoverLocalGames = true;
    std::string onGameExit = "desktop"; // "stop" | "desktop" | "launcher"
    std::string sessionMode = "auto";   // "auto" | "game" | "desktop"
    bool gamestreamHost = false;
    int gamestreamHttpPort = 47989;
    bool gamestreamAllowDoubleRefresh = true;
    // Whether paired devices may see this PC's screen, hear its sound and start
    // its apps. Off by default: a pairing made for controllers does not gain it.
    bool allowScreen = false;
    int screenPort = DEFAULT_SCREEN_PORT;
    // Opaque xdg-desktop-portal ScreenCast restore_token (persist_mode = 2) on
    // Wayland so interactive consent is asked once on the PC. Never logged and
    // always scrubbed from diagnostics.
    std::string screenRestoreToken;

    // D-95 virtual display, HDR10, physical monitor blanking, and sound
    // strategy preferences. Every key is optional in config.json with safe
    // backward-compatible defaults.
    std::string screenDisplayStrategy = "auto";
    bool screenMatchClientMode = true;
    std::string screenRefreshMultiplier = "2x";
    bool screenBlankPhysicalMonitors = false;
    std::string screenHdrMode = "auto";
    std::string screenPhysicalDisplayId;
    std::string screenSoundStrategy = "auto";

    // Protocol v8 multi-stream & pairing hardening preferences.
    uint32_t maxVirtualDisplays = 4; // clamped 1..8
    bool autoApproveGuestGamepad = true;
    // Path-B pairing (code shown on Dish, approved on PC with matching 4-digit code)
    // is allowed anytime by default; operators may disable it in Settings to require
    // opening the PC pairing window first.
    bool allowReversePairingWhenWindowClosed = true;

    // Controller audio (the emulated pad's own mic/speaker endpoints). On by
    // default because a DualSense that presents no audio endpoints is not the
    // pad the game expects. The off switch is not cosmetic: materializing an
    // audio-carrying persona means HIDMaestro installs its bundled signed
    // kernel USB transport on first use, so a host that wants nothing but the
    // user-mode input path has to be able to say so.
    bool controllerAudio = true;
    // The two directions, independently. A composite persona always carries
    // both endpoints, so these gate the WIRE and not the persona: the Windows
    // endpoints still exist, they just stop being pumped across the network.
    // Both off is not the same as controllerAudio=false, which declines the
    // persona -- and so the kernel transport -- outright.
    bool controllerAudioMic = true;
    bool controllerAudioSpeaker = true;
    // The haptics lane of the same OUT endpoint. Off stops both the waveform
    // stream and its rumble reduction: a host that turned haptics off wants no
    // haptics, in whatever form the client would have rendered them.
    bool controllerAudioHaptics = true;
    // Windows ranks a newly arrived endpoint above every endpoint the user has
    // ever chosen, so materializing the pad hands it the whole desktop's audio
    // by default -- which is what makes controller audio feel like it forwards
    // "everything". On means put the previous default back afterwards.
    bool controllerAudioKeepDefaultDevice = true;

    // Crash reporting to Sentry. Off by default (opt-in per D-72), matching
    // every Dish client so one switch means one thing across the family. A
    // release build additionally needs a DSN compiled in before this switch
    // can do anything -- see core/crash_reporting.h.
    bool crashReporting = false;
    std::string installDefaultsStamp;
};

// The two wire gates above, sampled together. One read means one lock rather
// than one per direction, and it keeps a frame from being judged against two
// different generations of the setting.
struct ControllerAudioPolicy {
    bool mic = true;
    bool speaker = true;
    bool haptics = true;
};

enum class LogLevel : uint8_t { INFO, WARN, ERR };

// Host-feature deny reasons (protocol constants, never localized).
inline const char* HOST_FEATURE_DENY_NOT_SUPPORTED = "notSupported";
inline const char* HOST_FEATURE_DENY_BACKEND_UNAVAILABLE = "backendUnavailable";
inline const char* HOST_FEATURE_DENY_DISABLED_BY_HOST = "disabledByHost";

// A platform with nothing built in says so whatever the switch is, so a client
// never asks the operator to turn on something that cannot work.
inline ScreenGrant decideScreenGrant(const HostMediaSupport& support, bool allowed) {
    if (!support.screenSupported) return {false, HOST_FEATURE_DENY_NOT_SUPPORTED};
    if (!allowed) return {false, HOST_FEATURE_DENY_DISABLED_BY_HOST};
    if (!support.screenAvailable) return {false, HOST_FEATURE_DENY_BACKEND_UNAVAILABLE};
    return {true, ""};
}

inline const char* UPSERT_ERROR_TOO_MANY_SESSIONS = "tooManySessions";

// Outcome of the declarative session upsert (PUT /api/connections).
struct SessionUpsertResult {
    bool ok = false;
    std::string error; // non-empty only when !ok
    std::string connectionId;
    uint32_t token = 0;
    uint8_t sessionSalt[SESSION_SALT_SIZE_V7] = {};
    size_t sessionSaltLen = SESSION_SALT_SIZE;
    uint16_t epoch = 0;
    int maxControllers = MAX_BACKEND_CONTROLLERS;
    std::vector<ControllerApplyResult> controllers;
    bool mouseControlGranted = false;
    std::string mouseControlDenyReason; // empty when granted
    bool keyboardControlRequested = false;
    bool keyboardControlGranted = false;
    std::string keyboardControlDenyReason;
    bool clipboardRequested = false;
    bool clipboardGranted = false;
    std::string clipboardDenyReason;
    bool screenRequested = false;
    ScreenGrant screen;
    int protocolVersion = PROTOCOL_VERSION;
};
