// SPDX-License-Identifier: LGPL-3.0-or-later

#include "client_adapter.h"
#include "core/wire_stats.h"
#include "core/bits.h"
#include "core/byte_order.h"
#include "core/hot_table.h"
#include "core/tracked_mutex.h"
#include "net/session_crypto.h"

#include <sodium.h>

#include <chrono>
#include <cstring>
#include <thread>

namespace {

constexpr size_t ACK_PAYLOAD_BYTES = 6;
constexpr auto FLUSH_DEADLINE = std::chrono::milliseconds(200);

#ifndef _WIN32
constexpr int SEND_FLAGS = MSG_DONTWAIT;
#else
constexpr int SEND_FLAGS = 0;
#endif

} // namespace

ClientAdapter::ClientAdapter() : queues_(std::make_unique<TxQueues>()) {
    txThread_ = std::thread(&ClientAdapter::txLoop, this);
}

ClientAdapter::~ClientAdapter() {
    stopping_.store(true, std::memory_order_release);
    wake_.notify();
    if (txThread_.joinable()) {
        blockingRegion("thread.join");
        txThread_.join();
    }
}

void ClientAdapter::setSocket(SOCKET sock) {
#ifdef _WIN32
    if (sock != INVALID_SOCKET) { (void)netSetNonBlocking(sock, true); }
#endif
    sock_.store(sock, std::memory_order_release);
}

void ClientAdapter::flush() noexcept {
    wake_.notify();
    const auto deadline = std::chrono::steady_clock::now() + FLUSH_DEADLINE;
    while (std::chrono::steady_clock::now() < deadline) {
        const bool empty = queues_->control.enqueued() == queues_->control.consumed() &&
                           queues_->audio.enqueued() == queues_->audio.consumed();
        if (empty && !sending_.load(std::memory_order_acquire)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void ClientAdapter::updateClientAddr(uint32_t, const std::string&, uint16_t) {}

void ClientAdapter::removeClientAddr(uint32_t) {}

uint32_t ClientAdapter::nextCounterForToken(uint32_t token) noexcept {
    TokenCounter* oldest = &counters_[0];
    for (TokenCounter& entry : counters_) {
        if (entry.token == token) {
            entry.lastUsed = ++counterClock_;
            return ++entry.counter;
        }
        if (entry.token == 0 || entry.lastUsed < oldest->lastUsed) oldest = &entry;
    }
    oldest->token = token;
    oldest->counter = 1;
    oldest->lastUsed = ++counterClock_;
    return 1;
}

void ClientAdapter::txLoop() {
    ScopedThreadRole role(ThreadRole::ClientTx);
    ControlTxMsg ctrl{};
    AudioTxMsg audio{};
    for (;;) {
        bool didWork = false;
        // Drain control messages ahead of audio so heartbeats, rumble, screen
        // notices, and session-close notifications are never starved by audio.
        while (queues_->control.pop(ctrl)) {
            didWork = true;
            sending_.store(true, std::memory_order_release);
            sealAndSendOnTxThread(ctrl.token, ctrl.key.data(), ctrl.clientAddr, ctrl.inner.data(),
                                  ctrl.len);
            sodium_memzero(ctrl.key.data(), ctrl.key.size());
            sending_.store(false, std::memory_order_release);
        }
        if (queues_->audio.pop(audio)) {
            didWork = true;
            sending_.store(true, std::memory_order_release);
            sealAndSendOnTxThread(audio.token, audio.key.data(), audio.clientAddr,
                                  audio.inner.data(), audio.len);
            sodium_memzero(audio.key.data(), audio.key.size());
            sending_.store(false, std::memory_order_release);
            continue;
        }
        if (didWork) continue;
        if (stopping_.load(std::memory_order_acquire)) break;
        wake_.wait(std::nullopt);
    }
}

void ClientAdapter::sealAndSendOnTxThread(uint32_t token, const uint8_t* key, uint64_t clientAddr,
                                          const uint8_t* inner, size_t innerLen) {
    const uint16_t msgType = satellite::readBE16(inner);
    const SOCKET sock = sock_.load(std::memory_order_acquire);
    if (sock == INVALID_SOCKET || clientAddr == 0) {
        satellite::g_wire.txUnroutable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (innerLen > static_cast<size_t>(MAX_INNER_MESSAGE_BYTES)) {
        satellite::g_wire.txOversize.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(clientAddrPort(clientAddr));
    addr.sin_addr.s_addr = clientAddrIPv4(clientAddr);

    // Monotonic per-token counter owned solely by the TX thread: guarantees
    // every datagram for a session leaves in strict nonce order with zero
    // cross-thread locks or spinlocks.
    const uint32_t counter = nextCounterForToken(token);

    uint8_t pkt[UDP_DATAGRAM_MAX_BYTES];
    static_assert(HEADER_SIZE + MAX_INNER_MESSAGE_BYTES + AUTH_TAG_SIZE == UDP_DATAGRAM_MAX_BYTES,
                  "the framed packet must land exactly on the datagram ceiling");
    unsigned long long ctLen = 0;
    if (!encryptPacket(key, CRYPTO_DIR_SERVER_TO_CLIENT, counter, token, inner, innerLen,
                       pkt + HEADER_SIZE, &ctLen)) {
        satellite::g_wire.txEncryptFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    pkt[0] = static_cast<uint8_t>(token >> 24U);
    pkt[1] = static_cast<uint8_t>(token >> 16U);
    pkt[2] = static_cast<uint8_t>(token >> 8U);
    pkt[3] = static_cast<uint8_t>(token);
    pkt[4] = static_cast<uint8_t>(counter >> 24U);
    pkt[5] = static_cast<uint8_t>(counter >> 16U);
    pkt[6] = static_cast<uint8_t>(counter >> 8U);
    pkt[7] = static_cast<uint8_t>(counter);

    const int sent =
        sendto(sock, reinterpret_cast<const char*>(pkt), static_cast<int>(HEADER_SIZE + ctLen),
               SEND_FLAGS, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (sent == SOCKET_ERROR) {
        satellite::g_wire.txSendFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    satellite::g_wire.recordOutbound(msgType, static_cast<size_t>(sent));
    dispatched_.fetch_add(1, std::memory_order_release);
}

void ClientAdapter::enqueueControl(uint32_t token, const uint8_t* key, const HotSlot* slot,
                                   const uint8_t* inner, size_t innerLen) noexcept {
    if (slot == nullptr || sock_.load(std::memory_order_acquire) == INVALID_SOCKET) {
        satellite::g_wire.txUnroutable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t clientAddr = slot->clientAddr.load(std::memory_order_acquire);
    if (clientAddr == 0) {
        satellite::g_wire.txUnroutable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (innerLen > MAX_CONTROL_INNER_BYTES) {
        satellite::g_wire.txOversize.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ControlTxMsg msg{};
    msg.token = token;
    std::memcpy(msg.key.data(), key, CRYPTO_KEY_SIZE);
    msg.clientAddr = clientAddr;
    msg.len = static_cast<uint16_t>(innerLen);
    std::memcpy(msg.inner.data(), inner, innerLen);
    if (!queues_->control.push(msg)) {
        satellite::g_wire.txSendFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    wake_.notify();
}

void ClientAdapter::enqueueAudio(uint32_t token, const uint8_t* key, const HotSlot* slot,
                                 const uint8_t* inner, size_t innerLen) noexcept {
    if (slot == nullptr || sock_.load(std::memory_order_acquire) == INVALID_SOCKET) {
        satellite::g_wire.txUnroutable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t clientAddr = slot->clientAddr.load(std::memory_order_acquire);
    if (clientAddr == 0) {
        satellite::g_wire.txUnroutable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (innerLen > static_cast<size_t>(MAX_INNER_MESSAGE_BYTES)) {
        satellite::g_wire.txOversize.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    AudioTxMsg msg{};
    msg.token = token;
    std::memcpy(msg.key.data(), key, CRYPTO_KEY_SIZE);
    msg.clientAddr = clientAddr;
    msg.len = static_cast<uint16_t>(innerLen);
    std::memcpy(msg.inner.data(), inner, innerLen);
    if (!queues_->audio.push(msg)) {
        satellite::g_wire.txSendFailed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    wake_.notify();
}

void ClientAdapter::sendHeartbeatAck(const SessionEndpoint& to, bool backendAvailable,
                                     uint8_t totalActiveControllers, uint16_t epoch,
                                     uint16_t activeBitmap) {
    // Wire: backendAvailable(1) + totalActiveControllers(1) + epoch(u16 BE) +
    // bitmap(u16 BE) = 6 bytes.
    uint8_t inner[INNER_HEADER_SIZE + ACK_PAYLOAD_BYTES];
    inner[0] = static_cast<uint8_t>(MSG_HEARTBEAT_ACK >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_HEARTBEAT_ACK);
    inner[2] = 0;
    inner[3] = static_cast<uint8_t>(ACK_PAYLOAD_BYTES);
    inner[4] = backendAvailable ? 1U : 0U;
    inner[5] = totalActiveControllers;
    satellite::writeBE16(inner + 6, epoch);
    satellite::writeBE16(inner + 8, activeBitmap);
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendSessionClose(const Connection& conn, uint8_t reason) {
    // Wire: reason(1). Best-effort; must go out BEFORE teardown while the
    // session key and address still exist.
    uint8_t inner[INNER_HEADER_SIZE + 1];
    inner[0] = static_cast<uint8_t>(MSG_SESSION_CLOSE >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_SESSION_CLOSE);
    inner[2] = 0;
    inner[3] = 1;
    inner[4] = reason;
    enqueueControl(conn.token, conn.sessionKey, conn.hot, inner, sizeof(inner));
}

void ClientAdapter::sendRumblePayload(uint32_t token, const uint8_t* key, const HotSlot* slot,
                                      uint8_t ctrlIdx, const RumbleReport& report) noexcept {
    // Wire: ctrlIdx+strong+weak+duration=7 bytes. Motor only; lightbar colour
    // is a separate message (sendLightbar / 0x000D).
    const uint16_t payloadLen = 7;

    uint8_t inner[4 + 7];
    inner[0] = static_cast<uint8_t>(MSG_RUMBLE >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_RUMBLE);
    inner[2] = static_cast<uint8_t>(payloadLen >> 8U);
    inner[3] = static_cast<uint8_t>(payloadLen);
    inner[4] = ctrlIdx;
    inner[5] = static_cast<uint8_t>(report.strongMagnitude >> 8U);
    inner[6] = static_cast<uint8_t>(report.strongMagnitude);
    inner[7] = static_cast<uint8_t>(report.weakMagnitude >> 8U);
    inner[8] = static_cast<uint8_t>(report.weakMagnitude);
    inner[9] = static_cast<uint8_t>(report.durationMs >> 8U);
    inner[10] = static_cast<uint8_t>(report.durationMs);
    enqueueControl(token, key, slot, inner, sizeof(inner));
}

void ClientAdapter::sendRumble(const Connection& conn, uint8_t ctrlIdx,
                               const RumbleReport& report) {
    sendRumblePayload(conn.token, conn.sessionKey, conn.hot, ctrlIdx, report);
}

void ClientAdapter::sendRumbleEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                       const RumbleReport& report) {
    sendRumblePayload(to.token, to.key, to.slot, ctrlIdx, report);
}

void ClientAdapter::sendLightbar(const Connection& conn, uint8_t ctrlIdx, uint8_t r, uint8_t g,
                                 uint8_t b) {
    // Wire: ctrlIdx(1)+r(1)+g(1)+b(1)=4 bytes.
    uint8_t inner[4 + 4];
    inner[0] = static_cast<uint8_t>(MSG_LIGHTBAR >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_LIGHTBAR);
    inner[2] = 0;
    inner[3] = 4;
    inner[4] = ctrlIdx;
    inner[5] = r;
    inner[6] = g;
    inner[7] = b;
    enqueueControl(conn.token, conn.sessionKey, conn.hot, inner, sizeof(inner));
}

void ClientAdapter::sendLightbarEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx, uint8_t r,
                                         uint8_t g, uint8_t b) {
    uint8_t inner[4 + 4];
    inner[0] = static_cast<uint8_t>(MSG_LIGHTBAR >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_LIGHTBAR);
    inner[2] = 0;
    inner[3] = 4;
    inner[4] = ctrlIdx;
    inner[5] = r;
    inner[6] = g;
    inner[7] = b;
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendTriggerEffects(const Connection& conn, uint8_t ctrlIdx,
                                       const TriggerEffectsReport& report) {
    // Wire: ctrlIdx(1) + left block(11) + right block(11) = 23 bytes, raw DS5
    // effect bytes forwarded verbatim.
    const uint16_t payloadLen = 1 + TRIGGER_EFFECTS_WIRE_PAYLOAD_BYTES;
    uint8_t inner[4 + 1 + TRIGGER_EFFECTS_WIRE_PAYLOAD_BYTES];
    inner[0] = static_cast<uint8_t>(MSG_TRIGGER_EFFECTS >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_TRIGGER_EFFECTS);
    inner[2] = static_cast<uint8_t>(payloadLen >> 8U);
    inner[3] = static_cast<uint8_t>(payloadLen);
    inner[4] = ctrlIdx;
    std::memcpy(inner + 5, report.left, TRIGGER_EFFECT_BLOCK_BYTES);
    std::memcpy(inner + 5 + TRIGGER_EFFECT_BLOCK_BYTES, report.right, TRIGGER_EFFECT_BLOCK_BYTES);
    enqueueControl(conn.token, conn.sessionKey, conn.hot, inner, sizeof(inner));
}

void ClientAdapter::sendTriggerEffectsEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                               const TriggerEffectsReport& report) {
    const uint16_t payloadLen = 1 + TRIGGER_EFFECTS_WIRE_PAYLOAD_BYTES;
    uint8_t inner[4 + 1 + TRIGGER_EFFECTS_WIRE_PAYLOAD_BYTES];
    inner[0] = static_cast<uint8_t>(MSG_TRIGGER_EFFECTS >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_TRIGGER_EFFECTS);
    inner[2] = static_cast<uint8_t>(payloadLen >> 8U);
    inner[3] = static_cast<uint8_t>(payloadLen);
    inner[4] = ctrlIdx;
    std::memcpy(inner + 5, report.left, TRIGGER_EFFECT_BLOCK_BYTES);
    std::memcpy(inner + 5 + TRIGGER_EFFECT_BLOCK_BYTES, report.right, TRIGGER_EFFECT_BLOCK_BYTES);
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendPlayerLeds(const Connection& conn, uint8_t ctrlIdx, uint8_t ledMask) {
    // Wire: ctrlIdx(1) + ledMask(1) = 2 bytes.
    uint8_t inner[4 + 2];
    inner[0] = static_cast<uint8_t>(MSG_PLAYER_LEDS >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_PLAYER_LEDS);
    inner[2] = 0;
    inner[3] = 2;
    inner[4] = ctrlIdx;
    inner[5] = ledMask;
    enqueueControl(conn.token, conn.sessionKey, conn.hot, inner, sizeof(inner));
}

void ClientAdapter::sendPlayerLedsEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                           uint8_t ledMask) {
    uint8_t inner[4 + 2];
    inner[0] = static_cast<uint8_t>(MSG_PLAYER_LEDS >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_PLAYER_LEDS);
    inner[2] = 0;
    inner[3] = 2;
    inner[4] = ctrlIdx;
    inner[5] = ledMask;
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendSpeakerAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                                     const uint8_t* opus, size_t opusLen) {
    sendAudioMessage(to, MSG_SPEAKER_AUDIO, ctrlIdx, seq, opus, opusLen);
}

void ClientAdapter::sendHapticAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                                    const uint8_t* opus, size_t opusLen) {
    sendAudioMessage(to, MSG_HAPTIC_AUDIO, ctrlIdx, seq, opus, opusLen);
}

void ClientAdapter::sendAudioMessage(const SessionEndpoint& to, uint16_t msgType, uint8_t ctrlIdx,
                                     uint16_t seq, const uint8_t* opus, size_t opusLen) {
    // Wire: ctrlIdx(1) + seq(u16 BE) + one Opus packet, the same shape for
    // every outbound audio lane. An empty packet would decode to nothing on
    // the far side, so it never leaves; an oversized one cannot be split (Opus
    // packets are atomic) and is dropped rather than truncated into a frame
    // the decoder would reject anyway.
    if (opusLen == 0) return;
    const size_t payloadLen = static_cast<size_t>(AUDIO_WIRE_HEADER_BYTES) + opusLen;
    if (payloadLen > static_cast<size_t>(MAX_INNER_PAYLOAD_BYTES)) return;

    uint8_t inner[INNER_HEADER_SIZE + MAX_INNER_PAYLOAD_BYTES];
    inner[0] = static_cast<uint8_t>(msgType >> 8U);
    inner[1] = static_cast<uint8_t>(msgType);
    inner[2] = static_cast<uint8_t>(payloadLen >> 8U);
    inner[3] = static_cast<uint8_t>(payloadLen);
    encodeAudioFrameHeader(inner + INNER_HEADER_SIZE, ctrlIdx, seq);
    std::memcpy(inner + INNER_HEADER_SIZE + AUDIO_WIRE_HEADER_BYTES, opus, opusLen);
    enqueueAudio(to.token, to.key, to.slot, inner, INNER_HEADER_SIZE + payloadLen);
}

void ClientAdapter::sendMicLed(const Connection& conn, uint8_t ctrlIdx, uint8_t state) {
    // Wire: ctrlIdx(1) + state(1) = 2 bytes, state is MIC_LED_STATE_*.
    uint8_t inner[4 + 2];
    inner[0] = static_cast<uint8_t>(MSG_MIC_LED >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_MIC_LED);
    inner[2] = 0;
    inner[3] = 2;
    inner[4] = ctrlIdx;
    inner[5] = state;
    enqueueControl(conn.token, conn.sessionKey, conn.hot, inner, sizeof(inner));
}

void ClientAdapter::sendMicLedEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx, uint8_t state) {
    uint8_t inner[4 + 2];
    inner[0] = static_cast<uint8_t>(MSG_MIC_LED >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_MIC_LED);
    inner[2] = 0;
    inner[3] = 2;
    inner[4] = ctrlIdx;
    inner[5] = state;
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendPointerRefused(const SessionEndpoint& to, uint8_t state) {
    // Wire: state(1) = POINTER_REFUSED_ACTIVE (1) | POINTER_REFUSED_CLEARED (0).
    uint8_t inner[INNER_HEADER_SIZE + POINTER_REFUSED_WIRE_PAYLOAD_BYTES];
    inner[0] = static_cast<uint8_t>(MSG_POINTER_REFUSED >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_POINTER_REFUSED);
    inner[2] = 0;
    inner[3] = static_cast<uint8_t>(POINTER_REFUSED_WIRE_PAYLOAD_BYTES);
    inner[INNER_HEADER_SIZE] = state;
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendSessionMode(const SessionEndpoint& to, const SessionModeMessage& msg) {
    // Wire: mode(1) + reason(1) + flags(u16 BE) + screenEpoch(u32 BE) = 8 bytes.
    uint8_t inner[INNER_HEADER_SIZE + SESSION_MODE_WIRE_PAYLOAD_BYTES] = {};
    inner[0] = static_cast<uint8_t>(MSG_SESSION_MODE >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_SESSION_MODE);
    inner[2] = 0;
    inner[3] = static_cast<uint8_t>(SESSION_MODE_WIRE_PAYLOAD_BYTES);
    inner[4] = msg.mode;
    inner[5] = msg.reason;
    satellite::bits::storeBe16(inner + 6, msg.flags);
    satellite::bits::storeBe32(inner + 8, msg.screenEpoch);
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}

void ClientAdapter::sendScreenState(const SessionEndpoint& to, uint32_t screenEpoch) {
    // Wire: screenEpoch(u32 BE).
    uint8_t inner[INNER_HEADER_SIZE + SCREEN_STATE_WIRE_PAYLOAD_BYTES];
    inner[0] = static_cast<uint8_t>(MSG_SCREEN_STATE >> 8U);
    inner[1] = static_cast<uint8_t>(MSG_SCREEN_STATE);
    inner[2] = 0;
    inner[3] = static_cast<uint8_t>(SCREEN_STATE_WIRE_PAYLOAD_BYTES);
    satellite::bits::storeBe32(inner + INNER_HEADER_SIZE, screenEpoch);
    enqueueControl(to.token, to.key, to.slot, inner, sizeof(inner));
}
