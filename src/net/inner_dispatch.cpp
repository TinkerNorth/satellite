// SPDX-License-Identifier: LGPL-3.0-or-later

// Split out of receiver.cpp so the length guards have no socket/crypto/globals
// dependency and can be unit tested with raw byte buffers.
#include "inner_dispatch.h"
#include "core/byte_order.h"
#include "core/wire_message.h"

#include "core/session_service.h"

// Every per-type length guard below MUST reject a short payload before its
// decoder runs, so a malformed packet can never read past `payload + msgLen`.
DispatchResult dispatchInnerMessage(SessionService& svc, uint32_t token, uint16_t msgType,
                                    const uint8_t* payload, uint16_t msgLen) {
    DispatchResult result;
    switch (satellite::classifyInbound(msgType)) {
    case satellite::InboundMessage::GamepadData: {
        if (msgLen < 1 + INPUT_WIRE_PAYLOAD_BYTES_V1) break;
        const uint8_t ctrlIdx = payload[0];
        const InputReport input = decodeInputReport(payload + 1, msgLen - 1u);
        result.wasGamepadData = true;
        result.gamepadOk = svc.handleGamepadData(token, ctrlIdx, input);
        result.handled = true;
        break;
    }
    case satellite::InboundMessage::HeartbeatPing: {
        // Any payload is a heartbeat, as it always was; four bytes or more
        // start with the client's screen epoch.
        result.carriedScreenEpoch = msgLen >= HEARTBEAT_SCREEN_EPOCH_BYTES;
        if (result.carriedScreenEpoch) {
            svc.handleHeartbeat(token, satellite::readBE32(payload));
        } else {
            svc.handleHeartbeat(token);
        }
        result.handled = true;
        break;
    }
    case satellite::InboundMessage::Motion: {
        // ctrlIdx(1) + MOTION_WIRE_PAYLOAD_BYTES(16) = 17 bytes. Explicit LE
        // shifts (not a struct memcpy) keep the wire byte-order-independent.
        if (msgLen < 1 + MOTION_WIRE_PAYLOAD_BYTES) break;
        uint8_t ctrlIdx = payload[0];
        MotionReport report = decodeMotionReport(payload + 1);
        svc.handleMotionData(token, ctrlIdx, report);
        result.handled = true;
        break;
    }
    case satellite::InboundMessage::Battery: {
        // Wire payload: ctrlIdx(1) + level(1) + status(1) = 3 bytes.
        if (msgLen < 3) break;
        uint8_t ctrlIdx = payload[0];
        BatteryReport report;
        report.level = payload[1];
        report.status = payload[2];
        svc.handleBatteryUpdate(token, ctrlIdx, report);
        result.handled = true;
        break;
    }
    case satellite::InboundMessage::Touchpad: {
        // ctrlIdx(1) + a version-shaped payload; the two generations differ in
        // length (15 vs 18 after ctrlIdx), so the frame length picks the decoder
        // and a v1 sender keeps working against a v2 satellite.
        if (msgLen < 1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V1) break;
        uint8_t ctrlIdx = payload[0];
        TouchpadReport report = (msgLen >= 1 + TOUCHPAD_WIRE_PAYLOAD_BYTES_V2)
                                    ? decodeTouchpadReportV2(payload + 1)
                                    : decodeTouchpadReportV1(payload + 1);
        svc.handleTouchpadData(token, ctrlIdx, report);
        result.handled = true;
        break;
    }
    case satellite::InboundMessage::Pointer: {
        // Protocol v5 session-scoped pointer (no leading ctrlIdx): 18-byte v2
        // pointer payload so mouse control works with 0 bound controllers.
        if (msgLen < TOUCHPAD_WIRE_PAYLOAD_BYTES_V2) break;
        const TouchpadReport report = decodeTouchpadReportV2(payload);
        svc.handlePointerData(token, report);
        result.handled = true;
        break;
    }
    case satellite::InboundMessage::MicAudio: {
        // ctrlIdx(1) + seq(u16 BE) + at least one Opus byte. Opus packets are
        // self-delimiting, so the frame length IS the packet length and there
        // is nothing else to parse here; the service owns validation and the
        // decode. A frame with a header but no Opus bytes is malformed, not a
        // silence frame (silence is a 1-byte DTX packet).
        if (msgLen < AUDIO_WIRE_MIN_PAYLOAD_BYTES) break;
        AudioFrameHeader hdr = decodeAudioFrameHeader(payload);
        svc.handleMicAudio(token, hdr.ctrlIdx, hdr.seq, payload + AUDIO_WIRE_HEADER_BYTES,
                           (size_t)(msgLen - AUDIO_WIRE_HEADER_BYTES));
        result.handled = true;
        break;
    }
    // Topology mutation is REST-only: the old registration opcodes no longer
    // exist, so anything carrying them is dropped here with every other
    // unknown type.
    case satellite::InboundMessage::Unknown:
        break;
    }
    return result;
}

bool parseInnerHeader(const uint8_t* plaintext, size_t ptLen, InnerHeader& out) {
    if (ptLen < static_cast<size_t>(INNER_HEADER_SIZE)) return false;
    out.msgType = satellite::readBE16(plaintext);
    out.msgLen = satellite::readBE16(plaintext + 2);
    return static_cast<size_t>(INNER_HEADER_SIZE) + out.msgLen <= ptLen;
}
