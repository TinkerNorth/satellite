// SPDX-License-Identifier: LGPL-3.0-or-later

#include "gamestream/gs_control_server.h"

#include "core/byte_order.h"
#include "core/tracked_mutex.h"
#include "core/sys/hot_thread_priority.h"
#include "net/net_compat.h"

#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <tuple>

#ifndef _WIN32
#include <poll.h>
#endif

namespace satellite::gamestream {
namespace {

float readF32Le(const uint8_t* p) noexcept {
    const uint32_t raw = readLE32(p);
    float v = 0.0F;
    std::memcpy(&v, &raw, sizeof(v));
    return v;
}

int16_t readBE16s(const uint8_t* p) noexcept { return bits::asInt16(readBE16(p)); }

uint64_t readLE64(const uint8_t* p) noexcept {
    return uint64_t{readLE32(p)} | (uint64_t{readLE32(p + 4)} << 32U);
}

void buildControlIvV2(uint32_t seq, char direction, std::array<uint8_t, 12>& iv) noexcept {
    iv.fill(0U);
    writeLE32(iv.data(), seq);
    iv[4] = static_cast<uint8_t>(direction);
}

void buildControlIvWolf(uint32_t seq, std::array<uint8_t, 16>& iv) noexcept {
    iv.fill(0U);
    iv[0] = static_cast<uint8_t>(seq & 0xFFU);
}

constexpr size_t ENET_CONNECT_CMD_LEN = 48U;
constexpr size_t ENET_VERIFY_CONNECT_CMD_LEN = 44U;
constexpr size_t ENET_ACK_CMD_LEN = 8U;
constexpr size_t ENET_DISCONNECT_CMD_LEN = 8U;
constexpr size_t ENET_PING_CMD_LEN = 4U;

} // namespace

// ── ControlCipher ────────────────────────────────────────────────────────────
struct ControlCipher::Impl {
    EVP_CIPHER_CTX* encV2 = nullptr;
    EVP_CIPHER_CTX* decV2 = nullptr;
    EVP_CIPHER_CTX* encWolf = nullptr;
    EVP_CIPHER_CTX* decWolf = nullptr;
    bool keySet = false;

    Impl()
        : encV2(EVP_CIPHER_CTX_new()), decV2(EVP_CIPHER_CTX_new()), encWolf(EVP_CIPHER_CTX_new()),
          decWolf(EVP_CIPHER_CTX_new()) {}

    ~Impl() {
        if (encV2 != nullptr) { EVP_CIPHER_CTX_free(encV2); }
        if (decV2 != nullptr) { EVP_CIPHER_CTX_free(decV2); }
        if (encWolf != nullptr) { EVP_CIPHER_CTX_free(encWolf); }
        if (decWolf != nullptr) { EVP_CIPHER_CTX_free(decWolf); }
    }

    static bool bindOne(EVP_CIPHER_CTX* ctx, bool encrypt, int ivLen,
                        const std::array<uint8_t, 16>& key) noexcept {
        if (ctx == nullptr) { return false; }
        const int init1 =
            encrypt ? EVP_EncryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr)
                    : EVP_DecryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr);
        if (init1 != 1) { return false; }
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, ivLen, nullptr) != 1) { return false; }
        const int init2 = encrypt ? EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), nullptr)
                                  : EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), nullptr);
        if (init2 != 1) { return false; }
        return EVP_CIPHER_CTX_set_padding(ctx, 0) == 1;
    }
};

ControlCipher::ControlCipher() : impl_(std::make_unique<Impl>()) {}
ControlCipher::~ControlCipher() = default;

bool ControlCipher::setKey(const std::array<uint8_t, 16>& key) noexcept {
    impl_->keySet = Impl::bindOne(impl_->encV2, true, 12, key) &&
                    Impl::bindOne(impl_->decV2, false, 12, key) &&
                    Impl::bindOne(impl_->encWolf, true, 16, key) &&
                    Impl::bindOne(impl_->decWolf, false, 16, key);
    return impl_->keySet;
}

size_t ControlCipher::seal(uint32_t seq, char direction, ControlCipherMode mode,
                           const uint8_t* plaintext, size_t ptLen, uint8_t* out,
                           size_t outCap) noexcept {
    if (!impl_->keySet || plaintext == nullptr || out == nullptr || ptLen == 0U ||
        ptLen > MAX_PLAINTEXT_BYTES || OVERHEAD_BYTES + ptLen > outCap) {
        return 0U;
    }

    EVP_CIPHER_CTX* ctx = nullptr;
    if (mode == ControlCipherMode::SunshineV2) {
        ctx = impl_->encV2;
        std::array<uint8_t, 12> iv{};
        buildControlIvV2(seq, direction, iv);
        if (EVP_EncryptInit_ex(ctx, nullptr, nullptr, nullptr, iv.data()) != 1) { return 0U; }
    } else {
        ctx = impl_->encWolf;
        std::array<uint8_t, 16> iv{};
        buildControlIvWolf(seq, iv);
        if (EVP_EncryptInit_ex(ctx, nullptr, nullptr, nullptr, iv.data()) != 1) { return 0U; }
    }

    uint8_t* ct = out + OVERHEAD_BYTES;
    int ctLen = 0;
    if (EVP_EncryptUpdate(ctx, ct, &ctLen, plaintext, static_cast<int>(ptLen)) != 1) { return 0U; }
    int finalLen = 0;
    if (EVP_EncryptFinal_ex(ctx, ct + ctLen, &finalLen) != 1) { return 0U; }
    const auto totalCt = static_cast<size_t>(ctLen) + static_cast<size_t>(finalLen);
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, out + 8) != 1) { return 0U; }

    writeLE16(out + 0, PKT_ENCRYPTED);
    writeLE16(out + 2, static_cast<uint16_t>(4U + 16U + totalCt));
    writeLE32(out + 4, seq);
    return OVERHEAD_BYTES + totalCt;
}

bool ControlCipher::open(char direction, ControlCipherMode mode, const uint8_t* packet,
                         size_t packetLen, uint8_t* out, size_t outCap, size_t& outLen,
                         uint32_t& outSeq) noexcept {
    if (!impl_->keySet || packet == nullptr || out == nullptr || packetLen < OVERHEAD_BYTES) {
        return false;
    }
    if (readLE16(packet + 0) != PKT_ENCRYPTED) { return false; }
    const size_t declared = readLE16(packet + 2);
    if (declared < 20U || declared + 4U > packetLen) { return false; }

    const uint32_t seq = readLE32(packet + 4);
    const uint8_t* tag = packet + 8;
    const uint8_t* ct = packet + OVERHEAD_BYTES;
    const size_t ctLen = declared - 20U;
    if (ctLen > outCap) { return false; }

    EVP_CIPHER_CTX* ctx = nullptr;
    if (mode == ControlCipherMode::SunshineV2) {
        ctx = impl_->decV2;
        std::array<uint8_t, 12> iv{};
        buildControlIvV2(seq, direction, iv);
        if (EVP_DecryptInit_ex(ctx, nullptr, nullptr, nullptr, iv.data()) != 1) { return false; }
    } else {
        ctx = impl_->decWolf;
        std::array<uint8_t, 16> iv{};
        buildControlIvWolf(seq, iv);
        if (EVP_DecryptInit_ex(ctx, nullptr, nullptr, nullptr, iv.data()) != 1) { return false; }
    }

    int ptLen = 0;
    if (ctLen > 0U && EVP_DecryptUpdate(ctx, out, &ptLen, ct, static_cast<int>(ctLen)) != 1) {
        return false;
    }
    std::array<uint8_t, 16> tagCopy{};
    std::memcpy(tagCopy.data(), tag, 16U);
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, tagCopy.data()) != 1) { return false; }
    int finalLen = 0;
    if (EVP_DecryptFinal_ex(ctx, out + ptLen, &finalLen) != 1) { return false; }

    outLen = static_cast<size_t>(ptLen) + static_cast<size_t>(finalLen);
    outSeq = seq;
    return true;
}

// ── ControlSession ───────────────────────────────────────────────────────────
ControlSession::ControlSession(IGameStreamInputBridge* inputBridge,
                               IGameStreamMediaBridge* mediaBridge,
                               GameStreamVideoSender* videoSender)
    : inputBridge_(inputBridge), mediaBridge_(mediaBridge), videoSender_(videoSender) {}

bool ControlSession::configure(const ControlSessionConfig& config) {
    config_ = config;
    permissions_.value.store(config.initialPermissions, std::memory_order_release);
    enetConnected_.store(false, std::memory_order_release);
    terminated_.store(false, std::memory_order_release);
    pingCount_.store(0U, std::memory_order_relaxed);
    droppedPermInputs_.store(0U, std::memory_order_relaxed);
    activeMode_.store(config.preferredCipherMode, std::memory_order_release);
    modeLocked_.store(false, std::memory_order_release);
    remotePeerId_ = 0U;
    txReliableSeq_ = 1U;
    txUnreliableSeq_ = 1U;
    txEncSeq_ = 0U;
    OutboundMsg discard;
    while (outboundRing_.pop(discard)) {}

    if (config.encryptControl) { return cipher_.setKey(config.riKey); }
    return true;
}

void ControlSession::setPacketSink(RawPacketSinkFn sink, void* user) noexcept {
    sinkFn_.store(nullptr, std::memory_order_seq_cst);
    while (sinkInFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
    sinkUser_.store(user, std::memory_order_relaxed);
    if (sink != nullptr) { sinkFn_.store(sink, std::memory_order_seq_cst); }
}

void ControlSession::setWakeCallback(WakeFn wake, void* user) noexcept {
    wakeFn_.store(nullptr, std::memory_order_seq_cst);
    while (wakeInFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
    wakeUser_.store(user, std::memory_order_relaxed);
    if (wake != nullptr) { wakeFn_.store(wake, std::memory_order_seq_cst); }
}

void ControlSession::clearWakeCallback() noexcept {
    wakeFn_.store(nullptr, std::memory_order_seq_cst);
    while (wakeInFlight_.load(std::memory_order_seq_cst) != 0U) { std::this_thread::yield(); }
    wakeUser_.store(nullptr, std::memory_order_relaxed);
}

bool ControlSession::checkPermission(uint32_t perms, uint32_t required) noexcept {
    if (!hasPermission(perms, required)) {
        droppedPermInputs_.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool ControlSession::enqueueOutbound(const OutboundMsg& msg) noexcept {
    if (!outboundRing_.push(msg)) { return false; }
    wakeInFlight_.fetch_add(1U, std::memory_order_seq_cst);
    if (const WakeFn fn = wakeFn_.load(std::memory_order_seq_cst); fn != nullptr) {
        fn(wakeUser_.load(std::memory_order_relaxed));
    }
    wakeInFlight_.fetch_sub(1U, std::memory_order_seq_cst);
    return true;
}

void ControlSession::emitRaw(const uint8_t* data, size_t len) noexcept {
    if (sinkFn_.load(std::memory_order_acquire) != nullptr) {
        sinkInFlight_.fetch_add(1U, std::memory_order_seq_cst);
        if (const RawPacketSinkFn fn = sinkFn_.load(std::memory_order_seq_cst); fn != nullptr) {
            fn(sinkUser_.load(std::memory_order_relaxed), data, len);
        }
        sinkInFlight_.fetch_sub(1U, std::memory_order_seq_cst);
    }
}

void ControlSession::sendEnetAck(uint8_t channelId, uint16_t relSeq, uint16_t sentTime) noexcept {
    // 2-byte ENet peer header (no sentTime) + 8-byte ACKNOWLEDGE command.
    writeBE16(enetCtrlTxBuf_.data() + 0, remotePeerId_ & 0x0FFFU);
    enetCtrlTxBuf_[2] = ENET_CMD_ACKNOWLEDGE;
    enetCtrlTxBuf_[3] = channelId;
    writeBE16(enetCtrlTxBuf_.data() + 4, txReliableSeq_);
    writeBE16(enetCtrlTxBuf_.data() + 6, relSeq);
    writeBE16(enetCtrlTxBuf_.data() + 8, sentTime);
    emitRaw(enetCtrlTxBuf_.data(), 2U + ENET_ACK_CMD_LEN);
}

void ControlSession::sendEnetVerifyConnect(uint16_t clientPeerId, uint32_t connectId) noexcept {
    // 4-byte ENet header + 44-byte VERIFY_CONNECT command.
    std::memset(enetCtrlTxBuf_.data(), 0, 4U + ENET_VERIFY_CONNECT_CMD_LEN);
    writeBE16(enetCtrlTxBuf_.data() + 0,
              static_cast<uint16_t>((clientPeerId & 0x0FFFU) | ENET_HEADER_FLAG_SENT_TIME));
    writeBE16(enetCtrlTxBuf_.data() + 2, 1U); // sentTime

    uint8_t* cmd = enetCtrlTxBuf_.data() + 4;
    cmd[0] = static_cast<uint8_t>(ENET_CMD_VERIFY_CONNECT | ENET_CMD_FLAG_ACKNOWLEDGE);
    cmd[1] = 0xFFU; // peer-level channel
    writeBE16(cmd + 2, txReliableSeq_++);
    writeBE16(cmd + 4, 0U);      // host outgoingPeerID
    cmd[6] = 0U;                 // incomingSessionID
    cmd[7] = 0U;                 // outgoingSessionID
    writeBE32(cmd + 8, 1400U);   // mtu
    writeBE32(cmd + 12, 32768U); // windowSize
    writeBE32(cmd + 16, 48U);    // channelCount (covers 0x00..0x2F)
    writeBE32(cmd + 20, 0U);     // incomingBandwidth
    writeBE32(cmd + 24, 0U);     // outgoingBandwidth
    writeBE32(cmd + 28, 5000U);  // packetThrottleInterval
    writeBE32(cmd + 32, 2U);     // packetThrottleAcceleration
    writeBE32(cmd + 36, 2U);     // packetThrottleDeceleration
    writeBE32(cmd + 40, connectId);
    emitRaw(enetCtrlTxBuf_.data(), 4U + ENET_VERIFY_CONNECT_CMD_LEN);
}

bool ControlSession::emitEnetFrame(uint8_t channelId, bool reliable, const uint8_t* payload,
                                   size_t len) noexcept {
    if (payload == nullptr || len == 0U || len > 1400U) { return false; }

    // 4-byte ENet header with sentTime.
    writeBE16(enetTxBuf_.data() + 0,
              static_cast<uint16_t>((remotePeerId_ & 0x0FFFU) | ENET_HEADER_FLAG_SENT_TIME));
    writeBE16(enetTxBuf_.data() + 2, txReliableSeq_);

    size_t off = 4U;
    if (reliable) {
        enetTxBuf_[off + 0] =
            static_cast<uint8_t>(ENET_CMD_SEND_RELIABLE | ENET_CMD_FLAG_ACKNOWLEDGE);
        enetTxBuf_[off + 1] = channelId;
        writeBE16(enetTxBuf_.data() + off + 2, txReliableSeq_++);
        writeBE16(enetTxBuf_.data() + off + 4, static_cast<uint16_t>(len));
        off += 6U;
    } else {
        enetTxBuf_[off + 0] = ENET_CMD_SEND_UNRELIABLE;
        enetTxBuf_[off + 1] = channelId;
        writeBE16(enetTxBuf_.data() + off + 2, txReliableSeq_);
        writeBE16(enetTxBuf_.data() + off + 4, txUnreliableSeq_++);
        writeBE16(enetTxBuf_.data() + off + 6, static_cast<uint16_t>(len));
        off += 8U;
    }

    static_assert(12U + 1400U <= std::tuple_size_v<decltype(enetTxBuf_)>,
                  "enetTxBuf_ fits max ENet header + 1400B payload");
    std::memcpy(enetTxBuf_.data() + off, payload, len);
    emitRaw(enetTxBuf_.data(), off + len);
    return true;
}

bool ControlSession::handleEnetDatagram(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len < 2U) { return false; }
    const uint16_t peerWord = readBE16(data);
    const bool hasSentTime = (peerWord & ENET_HEADER_FLAG_SENT_TIME) != 0U;
    size_t offset = hasSentTime ? 4U : 2U;
    if (offset > len) { return false; }
    const uint16_t sentTime = hasSentTime ? readBE16(data + 2) : uint16_t{0U};

    bool handledAny = false;
    while (offset + 4U <= len) {
        const uint8_t cmdByte = data[offset + 0];
        const uint8_t cmdType = cmdByte & ENET_CMD_MASK;
        const bool needAck = (cmdByte & ENET_CMD_FLAG_ACKNOWLEDGE) != 0U;
        const uint8_t channelId = data[offset + 1];
        const uint16_t relSeq = readBE16(data + offset + 2);

        switch (cmdType) {
        case ENET_CMD_ACKNOWLEDGE:
            if (offset + ENET_ACK_CMD_LEN > len) { return handledAny; }
            offset += ENET_ACK_CMD_LEN;
            handledAny = true;
            break;

        case ENET_CMD_CONNECT: {
            if (offset + ENET_CONNECT_CMD_LEN > len) { return handledAny; }
            const uint16_t clientPeerId = readBE16(data + offset + 4);
            const uint32_t connectId = readBE32(data + offset + 40);
            const uint32_t connectData = readBE32(data + offset + 44);
            // Validate X-SS-Connect-Data when configured.
            if (config_.connectData != 0U && connectData != 0U &&
                connectData != config_.connectData) {
                return false;
            }
            remotePeerId_ = clientPeerId;
            enetConnected_.store(true, std::memory_order_release);
            sendEnetVerifyConnect(clientPeerId, connectId);
            offset += ENET_CONNECT_CMD_LEN;
            handledAny = true;
            break;
        }

        case ENET_CMD_VERIFY_CONNECT:
            if (offset + ENET_VERIFY_CONNECT_CMD_LEN > len) { return handledAny; }
            offset += ENET_VERIFY_CONNECT_CMD_LEN;
            handledAny = true;
            break;

        case ENET_CMD_DISCONNECT:
            if (offset + ENET_DISCONNECT_CMD_LEN > len) { return handledAny; }
            if (needAck) { sendEnetAck(channelId, relSeq, sentTime); }
            enetConnected_.store(false, std::memory_order_release);
            terminated_.store(true, std::memory_order_release);
            offset += ENET_DISCONNECT_CMD_LEN;
            handledAny = true;
            break;

        case ENET_CMD_PING:
            if (needAck) { sendEnetAck(channelId, relSeq, sentTime); }
            offset += ENET_PING_CMD_LEN;
            handledAny = true;
            break;

        case ENET_CMD_SEND_RELIABLE: {
            if (offset + 6U > len) { return handledAny; }
            const uint16_t payloadLen = readBE16(data + offset + 4);
            if (offset + 6U + payloadLen > len) { return handledAny; }
            if (needAck) { sendEnetAck(channelId, relSeq, sentTime); }
            handleControlPacket(data + offset + 6U, payloadLen);
            offset += 6U + payloadLen;
            handledAny = true;
            break;
        }

        case ENET_CMD_SEND_UNRELIABLE: {
            if (offset + 8U > len) { return handledAny; }
            const uint16_t payloadLen = readBE16(data + offset + 6);
            if (offset + 8U + payloadLen > len) { return handledAny; }
            handleControlPacket(data + offset + 8U, payloadLen);
            offset += 8U + payloadLen;
            handledAny = true;
            break;
        }

        default:
            return handledAny;
        }
    }
    return handledAny;
}

bool ControlSession::handleControlPacket(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len < 4U) { return false; }
    const uint16_t pktType = readLE16(data);

    if (pktType == PKT_ENCRYPTED) {
        size_t ptLen = 0U;
        uint32_t seq = 0U;
        const ControlCipherMode curMode = activeMode_.load(std::memory_order_acquire);
        bool ok = cipher_.open('C', curMode, data, len, decryptBuf_.data(), decryptBuf_.size(),
                               ptLen, seq);
        if (!ok && !modeLocked_.load(std::memory_order_acquire)) {
            const ControlCipherMode altMode = curMode == ControlCipherMode::SunshineV2
                                                  ? ControlCipherMode::WolfCompat
                                                  : ControlCipherMode::SunshineV2;
            ok = cipher_.open('C', altMode, data, len, decryptBuf_.data(), decryptBuf_.size(),
                              ptLen, seq);
            if (ok) { activeMode_.store(altMode, std::memory_order_release); }
        }
        if (!ok) { return false; }
        modeLocked_.store(true, std::memory_order_release);
        return handlePlaintextControl(decryptBuf_.data(), ptLen);
    }

    // Reject unencrypted control packets when SS_ENC_CONTROL_V2 is mandated.
    if (config_.encryptControl) { return false; }
    return handlePlaintextControl(data, len);
}

bool ControlSession::handlePlaintextControl(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len < 4U) { return false; }
    const uint16_t type = readLE16(data + 0);
    const uint16_t declaredLen = readLE16(data + 2);
    if (size_t{4U} + declaredLen > len) { return false; }
    const uint8_t* body = data + 4;
    const size_t bodyLen = declaredLen;

    switch (type) {
    case PKT_PERIODIC_PING:
        pingCount_.fetch_add(1U, std::memory_order_relaxed);
        return true;

    case PKT_LOSS_STATS:
    case PKT_START_A:
    case PKT_START_B:
        return true;

    case PKT_TERMINATION:
    case PKT_TERMINATION_LEGACY:
        terminated_.store(true, std::memory_order_release);
        return true;

    case PKT_INPUT_DATA:
        return handleInputData(body, bodyLen);

    case PKT_REQUEST_IDR: {
        VideoFeedbackEvent ev;
        ev.kind = VideoFeedbackEvent::Kind::RequestIdr;
        if (videoSender_ != nullptr) { videoSender_->onVideoFeedback(ev); }
        if (mediaBridge_ != nullptr) { mediaBridge_->onVideoFeedback(ev); }
        return true;
    }

    case PKT_INVALIDATE_REF_FRAMES: {
        if (bodyLen < 16U) { return false; }
        VideoFeedbackEvent ev;
        ev.kind = VideoFeedbackEvent::Kind::InvalidateRefFrames;
        ev.firstLostFrame = readLE64(body + 0);
        ev.lastLostFrame = readLE64(body + 8);
        if (videoSender_ != nullptr) { videoSender_->onVideoFeedback(ev); }
        if (mediaBridge_ != nullptr) { mediaBridge_->onVideoFeedback(ev); }
        return true;
    }

    case PKT_FRAME_FEC_STATUS: {
        if (bodyLen < 21U) { return false; }
        VideoFeedbackEvent ev;
        ev.kind = VideoFeedbackEvent::Kind::FrameFecStatus;
        ev.frameIndex = readLE32(body + 0);
        ev.highestRcvdSeq = readLE16(body + 4);
        ev.nextContiguousSeq = readLE16(body + 6);
        ev.missingBeforeHighest = readLE16(body + 8);
        ev.totalDataShards = readLE16(body + 10);
        ev.totalParityShards = readLE16(body + 12);
        ev.receivedDataShards = readLE16(body + 14);
        ev.receivedParityShards = readLE16(body + 16);
        ev.fecPct = body[18];
        ev.blockIndex = body[19];
        ev.blockCount = body[20];
        if (videoSender_ != nullptr) { videoSender_->onVideoFeedback(ev); }
        if (mediaBridge_ != nullptr) { mediaBridge_->onVideoFeedback(ev); }
        return true;
    }

    case PKT_CLIPBOARD_SYNC: {
        const uint32_t perms = permissions_.value.load(std::memory_order_acquire);
        if (!hasPermission(perms, PERM_CLIPBOARD_SET)) {
            droppedPermInputs_.fetch_add(1U, std::memory_order_relaxed);
            return true;
        }
        if (inputBridge_ != nullptr && bodyLen > 0U) {
            inputBridge_->onClipboardSet(
                std::string_view(reinterpret_cast<const char*>(body), bodyLen));
        }
        return true;
    }

    default:
        return false;
    }
}

// Decodes Moonlight controller input messages (multi-controller state, arrival,
// touchpad, motion sensors, and battery reports) after permission enforcement.
bool ControlSession::handleControllerInput(uint32_t inputType, const uint8_t* p, size_t pLen,
                                           uint32_t perms) noexcept {
    switch (inputType) {
    case INPUT_CONTROLLER_MULTI: {
        if (pLen < 26U) { return false; }
        if (!checkPermission(perms, PERM_CONTROLLER_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            GamepadState st;
            st.slot = static_cast<uint8_t>(readLE16(p + 2) & 0x0FU);
            st.activeMask = readLE16(p + 4);
            const uint32_t lowButtons = readLE16(p + 8);
            const uint32_t highButtons = readLE16(p + 22);
            st.buttons = lowButtons | (highButtons << 16U);
            st.leftTrigger = p[10];
            st.rightTrigger = p[11];
            st.leftX = readLE16s(p + 12);
            st.leftY = readLE16s(p + 14);
            st.rightX = readLE16s(p + 16);
            st.rightY = readLE16s(p + 18);
            inputBridge_->onGamepad(st);
        }
        return true;
    }

    case INPUT_CONTROLLER_ARRIVAL: {
        if (pLen < 8U) { return false; }
        if (!checkPermission(perms, PERM_CONTROLLER_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            ControllerArrivalEvent ev;
            ev.slot = p[0];
            ev.type = p[1];
            ev.capabilities = p[2];
            ev.supportedButtons = readLE32(p + 4);
            inputBridge_->onControllerArrival(ev);
        }
        return true;
    }

    case INPUT_CONTROLLER_TOUCH: {
        if (pLen < 20U) { return false; }
        if (!checkPermission(perms, PERM_CONTROLLER_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            ControllerTouchpadEvent ev;
            ev.slot = p[0];
            ev.eventType = p[1];
            ev.pointerId = readLE32(p + 4);
            ev.x = readF32Le(p + 8);
            ev.y = readF32Le(p + 12);
            ev.pressure = readF32Le(p + 16);
            inputBridge_->onControllerTouchpad(ev);
        }
        return true;
    }

    case INPUT_CONTROLLER_MOTION: {
        if (pLen < 16U) { return false; }
        if (!checkPermission(perms, PERM_CONTROLLER_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            ControllerMotionEvent ev;
            ev.slot = p[0];
            ev.motionType = p[1];
            ev.x = readF32Le(p + 4);
            ev.y = readF32Le(p + 8);
            ev.z = readF32Le(p + 12);
            inputBridge_->onControllerMotion(ev);
        }
        return true;
    }

    case INPUT_CONTROLLER_BATTERY: {
        if (pLen < 4U) { return false; }
        if (!checkPermission(perms, PERM_CONTROLLER_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            ControllerBatteryEvent ev;
            ev.slot = p[0];
            ev.state = p[1];
            ev.percentage = p[2];
            inputBridge_->onControllerBattery(ev);
        }
        return true;
    }

    default:
        return false;
    }
}

// Decodes keyboard, UTF-8 text, and relative/absolute mouse input packets after
// verifying per-client keyboard or mouse permissions.
bool ControlSession::handleKeyboardMouseInput(uint32_t inputType, const uint8_t* p, size_t pLen,
                                              uint32_t perms) noexcept {
    switch (inputType) {
    case INPUT_KEYBOARD_DOWN:
    case INPUT_KEYBOARD_UP: {
        if (pLen < 4U) { return false; }
        if (!checkPermission(perms, PERM_KEYBOARD_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            KeyboardEvent ev;
            ev.flags = p[0];
            ev.vkCode = static_cast<uint16_t>(readLE16(p + 1) & 0x00FFU);
            ev.modifiers = p[3];
            ev.down = (inputType == INPUT_KEYBOARD_DOWN);
            inputBridge_->onKeyboard(ev);
        }
        return true;
    }

    case INPUT_UTF8_TEXT: {
        if (pLen == 0U || pLen > 64U) { return false; }
        if (!checkPermission(perms, PERM_KEYBOARD_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            Utf8TextEvent ev;
            ev.length = static_cast<uint8_t>(pLen);
            std::memcpy(ev.bytes.data(), p, pLen);
            inputBridge_->onUtf8Text(ev);
        }
        return true;
    }

    case INPUT_MOUSE_MOVE_REL: {
        if (pLen < 4U) { return false; }
        if (!checkPermission(perms, PERM_MOUSE_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            RelativeMouseEvent ev;
            ev.dx = readBE16s(p + 0);
            ev.dy = readBE16s(p + 2);
            inputBridge_->onRelativeMouse(ev);
        }
        return true;
    }

    case INPUT_MOUSE_MOVE_ABS: {
        if (pLen < 10U) { return false; }
        if (!checkPermission(perms, PERM_MOUSE_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            AbsoluteMouseEvent ev;
            ev.x = readBE16s(p + 0);
            ev.y = readBE16s(p + 2);
            ev.refWidth = readBE16s(p + 6);
            ev.refHeight = readBE16s(p + 8);
            inputBridge_->onAbsoluteMouse(ev);
        }
        return true;
    }

    case INPUT_MOUSE_BUTTON_DOWN:
    case INPUT_MOUSE_BUTTON_UP: {
        if (pLen < 1U) { return false; }
        if (!checkPermission(perms, PERM_MOUSE_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            MouseButtonEvent ev;
            ev.button = p[0];
            ev.down = (inputType == INPUT_MOUSE_BUTTON_DOWN);
            inputBridge_->onMouseButton(ev);
        }
        return true;
    }

    case INPUT_MOUSE_SCROLL:
    case INPUT_MOUSE_HSCROLL: {
        if (pLen < 2U) { return false; }
        if (!checkPermission(perms, PERM_MOUSE_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            MouseScrollEvent ev;
            ev.delta = readBE16s(p + 0);
            ev.horizontal = (inputType == INPUT_MOUSE_HSCROLL);
            inputBridge_->onMouseScroll(ev);
        }
        return true;
    }

    default:
        return false;
    }
}

// Decodes multi-touch, stylus/pen, and Apollo clipboard-set input messages
// after enforcing touch, pen, or clipboard permissions.
bool ControlSession::handleTouchPenClipboardInput(uint32_t inputType, const uint8_t* p, size_t pLen,
                                                  uint32_t perms) noexcept {
    switch (inputType) {
    case INPUT_MULTI_TOUCH: {
        if (pLen < 24U) { return false; }
        if (!checkPermission(perms, PERM_TOUCH_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            TouchEvent ev;
            ev.eventType = p[0];
            ev.rotation = readLE16(p + 2);
            ev.pointerId = readLE32(p + 4);
            ev.x = readF32Le(p + 8);
            ev.y = readF32Le(p + 12);
            ev.pressureOrDistance = readF32Le(p + 16);
            if (pLen >= 28U) {
                ev.contactAreaMajor = readF32Le(p + 20);
                ev.contactAreaMinor = readF32Le(p + 24);
            } else {
                ev.contactAreaMajor = static_cast<float>(readLE16(p + 20)) / 65535.0F;
                ev.contactAreaMinor = static_cast<float>(readLE16(p + 22)) / 65535.0F;
            }
            inputBridge_->onTouch(ev);
        }
        return true;
    }

    case INPUT_PEN: {
        if (pLen < 24U) { return false; }
        if (!checkPermission(perms, PERM_PEN_INPUT)) { return true; }
        if (inputBridge_ != nullptr) {
            PenEvent ev;
            ev.eventType = p[0];
            ev.toolType = p[1];
            ev.penButtons = p[2];
            ev.tilt = p[3];
            ev.x = readF32Le(p + 4);
            ev.y = readF32Le(p + 8);
            ev.pressureOrDistance = readF32Le(p + 12);
            ev.rotation = readLE16(p + 16);
            ev.contactAreaMajor = static_cast<float>(readLE16(p + 18)) / 65535.0F;
            ev.contactAreaMinor = static_cast<float>(readLE16(p + 20)) / 65535.0F;
            inputBridge_->onPen(ev);
        }
        return true;
    }

    case INPUT_CLIPBOARD_SET: {
        if (!checkPermission(perms, PERM_CLIPBOARD_SET)) { return true; }
        if (inputBridge_ != nullptr && pLen > 0U) {
            inputBridge_->onClipboardSet(std::string_view(reinterpret_cast<const char*>(p), pLen));
        }
        return true;
    }

    default:
        return false;
    }
}

// Validates the 0x0206 input envelope ([dataSize BE u32][inputType LE u32]) and
// dispatches to the controller, keyboard/mouse, or touch/pen/clipboard decoder.
bool ControlSession::handleInputData(const uint8_t* body, size_t bodyLen) noexcept {
    if (bodyLen < 8U) { return false; }
    const uint32_t dataSize = readBE32(body + 0);
    if (dataSize < 4U || size_t{4U} + dataSize > bodyLen) { return false; }
    const uint32_t inputType = readLE32(body + 4);
    const uint8_t* p = body + 8;
    const size_t pLen = dataSize - 4U;
    const uint32_t perms = permissions_.value.load(std::memory_order_acquire);

    switch (inputType) {
    case INPUT_CONTROLLER_MULTI:
    case INPUT_CONTROLLER_ARRIVAL:
    case INPUT_CONTROLLER_TOUCH:
    case INPUT_CONTROLLER_MOTION:
    case INPUT_CONTROLLER_BATTERY:
        return handleControllerInput(inputType, p, pLen, perms);

    case INPUT_KEYBOARD_DOWN:
    case INPUT_KEYBOARD_UP:
    case INPUT_UTF8_TEXT:
    case INPUT_MOUSE_MOVE_REL:
    case INPUT_MOUSE_MOVE_ABS:
    case INPUT_MOUSE_BUTTON_DOWN:
    case INPUT_MOUSE_BUTTON_UP:
    case INPUT_MOUSE_SCROLL:
    case INPUT_MOUSE_HSCROLL:
        return handleKeyboardMouseInput(inputType, p, pLen, perms);

    case INPUT_MULTI_TOUCH:
    case INPUT_PEN:
    case INPUT_CLIPBOARD_SET:
        return handleTouchPenClipboardInput(inputType, p, pLen, perms);

    default:
        return false;
    }
}

bool ControlSession::queueRumble(const RumbleFeedback& fb) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = false;
    msg.length = 14U;
    writeLE16(msg.payload.data() + 0, PKT_RUMBLE_DATA);
    writeLE16(msg.payload.data() + 2, 10U);
    writeLE32(msg.payload.data() + 4, 0U);
    writeLE16(msg.payload.data() + 8, fb.slot);
    writeLE16(msg.payload.data() + 10, fb.lowFreq);
    writeLE16(msg.payload.data() + 12, fb.highFreq);
    return enqueueOutbound(msg);
}

bool ControlSession::queueTriggerRumble(const TriggerRumbleFeedback& fb) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = false;
    msg.length = 10U;
    writeLE16(msg.payload.data() + 0, PKT_RUMBLE_TRIGGERS);
    writeLE16(msg.payload.data() + 2, 6U);
    writeLE16(msg.payload.data() + 4, fb.slot);
    writeLE16(msg.payload.data() + 6, fb.leftTrigger);
    writeLE16(msg.payload.data() + 8, fb.rightTrigger);
    return enqueueOutbound(msg);
}

bool ControlSession::queueMotionEventState(const MotionStateFeedback& fb) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = true;
    msg.length = 9U;
    writeLE16(msg.payload.data() + 0, PKT_MOTION_EVENT);
    writeLE16(msg.payload.data() + 2, 5U);
    writeLE16(msg.payload.data() + 4, fb.slot);
    writeLE16(msg.payload.data() + 6, fb.reportRateHz);
    msg.payload[8] = fb.motionType;
    return enqueueOutbound(msg);
}

bool ControlSession::queueRgbLed(const RgbLedFeedback& fb) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = false;
    msg.length = 9U;
    writeLE16(msg.payload.data() + 0, PKT_RGB_LED);
    writeLE16(msg.payload.data() + 2, 5U);
    writeLE16(msg.payload.data() + 4, fb.slot);
    msg.payload[6] = fb.r;
    msg.payload[7] = fb.g;
    msg.payload[8] = fb.b;
    return enqueueOutbound(msg);
}

bool ControlSession::queueAdaptiveTriggers(const AdaptiveTriggerFeedback& fb) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = true;
    msg.length = 29U; // header(4) + ctrl(2) + flags(1) + left(11) + right(11)
    writeLE16(msg.payload.data() + 0, PKT_ADAPTIVE_TRIGGERS);
    writeLE16(msg.payload.data() + 2, 25U);
    writeLE16(msg.payload.data() + 4, fb.slot);
    msg.payload[6] = fb.eventFlags;
    std::memcpy(msg.payload.data() + 7, fb.leftBlock.data(), 11U);
    std::memcpy(msg.payload.data() + 18, fb.rightBlock.data(), 11U);
    return enqueueOutbound(msg);
}

bool ControlSession::queuePlayerLeds(const PlayerLedsFeedback& fb) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = true;
    msg.length = 7U;
    writeLE16(msg.payload.data() + 0, PKT_PLAYER_LEDS);
    writeLE16(msg.payload.data() + 2, 3U);
    writeLE16(msg.payload.data() + 4, fb.slot);
    msg.payload[6] = fb.ledMask;
    return enqueueOutbound(msg);
}

bool ControlSession::queueHdrMode(bool enabled, const HdrMetadata& meta) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_URGENT;
    msg.reliable = true;
    msg.length = 29U; // header(4) + enabled(1) + SS_HDR_METADATA(24)
    writeLE16(msg.payload.data() + 0, PKT_HDR_MODE);
    writeLE16(msg.payload.data() + 2, 25U);
    msg.payload[4] = enabled ? 1U : 0U;
    for (size_t i = 0; i < 6U; ++i) {
        writeLE16(msg.payload.data() + 5 + (i * 2U), meta.displayPrimaries[i]);
    }
    writeLE16(msg.payload.data() + 17, meta.whitePointX);
    writeLE16(msg.payload.data() + 19, meta.whitePointY);
    writeLE16(msg.payload.data() + 21, meta.maxDisplayLuminance);
    writeLE16(msg.payload.data() + 23, meta.minDisplayLuminance);
    writeLE16(msg.payload.data() + 25, meta.maxContentLightLevel);
    writeLE16(msg.payload.data() + 27, meta.maxFrameAverageLightLevel);
    return enqueueOutbound(msg);
}

bool ControlSession::queueClipboardSync(std::string_view utf8) noexcept {
    if (!hasPermission(permissions_.value.load(std::memory_order_acquire), PERM_CLIPBOARD_READ)) {
        return false;
    }
    if (utf8.empty() || utf8.size() + 4U > 512U) { return false; }
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_GENERIC;
    msg.reliable = true;
    msg.length = static_cast<uint16_t>(4U + utf8.size());
    writeLE16(msg.payload.data() + 0, PKT_CLIPBOARD_SYNC);
    writeLE16(msg.payload.data() + 2, static_cast<uint16_t>(utf8.size()));
    std::memcpy(msg.payload.data() + 4, utf8.data(), utf8.size());
    return enqueueOutbound(msg);
}

bool ControlSession::queueTermination(uint32_t reason) noexcept {
    OutboundMsg msg;
    msg.channelId = CTRL_CHANNEL_URGENT;
    msg.reliable = true;
    msg.length = 8U;
    writeLE16(msg.payload.data() + 0, PKT_TERMINATION);
    writeLE16(msg.payload.data() + 2, 4U);
    writeBE32(msg.payload.data() + 4, reason);
    return enqueueOutbound(msg);
}

size_t ControlSession::drainOutbound() noexcept {
    size_t sent = 0U;
    OutboundMsg msg;
    while (outboundRing_.pop(msg)) {
        const uint8_t* wirePayload = msg.payload.data();
        size_t wireLen = msg.length;
        if (config_.encryptControl) {
            const ControlCipherMode mode = activeMode_.load(std::memory_order_acquire);
            wireLen = cipher_.seal(++txEncSeq_, 'H', mode, msg.payload.data(), msg.length,
                                   encryptBuf_.data(), encryptBuf_.size());
            if (wireLen == 0U) { continue; }
            wirePayload = encryptBuf_.data();
        }
        if (emitEnetFrame(msg.channelId, msg.reliable, wirePayload, wireLen)) { ++sent; }
    }
    return sent;
}

// ── Live GameStreamControlServer (event-driven 1 ms wake loop) ───────────────
struct GameStreamControlServer::Transport {
    std::atomic<intptr_t> udpSock{-1};
#ifdef _WIN32
    std::atomic<void*> wakeEvent{nullptr};
    std::atomic<void*> sockEvent{nullptr};
#else
    std::atomic<int> wakePipeRead{-1};
    std::atomic<int> wakePipeWrite{-1};
#endif
    std::atomic<bool> hasPeer{false};
    std::array<uint64_t, 4> peerAddrStorage{};
    uint32_t peerAddrLen = 0U;

    void wakeLoop() noexcept {
#ifdef _WIN32
        if (void* const ev = wakeEvent.load(std::memory_order_acquire); ev != nullptr) {
            ::SetEvent(static_cast<HANDLE>(ev));
        }
#else
        const int wfd = wakePipeWrite.load(std::memory_order_acquire);
        if (wfd >= 0) {
            const uint8_t byte = 1U;
            const ssize_t ignored = ::write(wfd, &byte, 1U);
            (void)ignored;
        }
#endif
    }

    void sendToPeer(const uint8_t* data, size_t len) noexcept {
        const auto fd = udpSock.load(std::memory_order_acquire);
        if (fd < 0 || !hasPeer.load(std::memory_order_acquire)) { return; }
        ::sendto(static_cast<SOCKET>(fd), reinterpret_cast<const char*>(data),
                 static_cast<int>(len), 0,
                 reinterpret_cast<const sockaddr*>(peerAddrStorage.data()),
                 static_cast<socklen_t>(peerAddrLen));
    }
};

GameStreamControlServer::GameStreamControlServer(ControlSession& session)
    : session_(session), transport_(std::make_unique<Transport>()) {}

GameStreamControlServer::~GameStreamControlServer() { stop(); }

void GameStreamControlServer::udpSinkThunk(void* user, const uint8_t* data, size_t len) noexcept {
    static_cast<Transport*>(user)->sendToPeer(data, len);
}

void GameStreamControlServer::wakeThunk(void* user) noexcept {
    static_cast<Transport*>(user)->wakeLoop();
}

void GameStreamControlServer::wakeLoop() noexcept { transport_->wakeLoop(); }

void GameStreamControlServer::drainPendingConfigs() {
    ControlSessionConfig cfg;
    while (pendingConfigs_.pop(cfg)) {
        (void)session_.configure(cfg);
        configAppliedCount_.fetch_add(1U, std::memory_order_release);
    }
}

void GameStreamControlServer::enqueueConfigure(const ControlSessionConfig& config) {
    if (!running_.load(std::memory_order_acquire)) {
        (void)session_.configure(config);
        return;
    }
    while (!pendingConfigs_.push(config)) {
        if (!running_.load(std::memory_order_acquire) ||
            stopRequested_.load(std::memory_order_acquire)) {
            return;
        }
        wakeLoop();
        std::this_thread::yield();
    }
    const uint64_t target = pendingConfigs_.enqueued();
    wakeLoop();
    // Wait synchronously for the control worker thread to apply the new session
    // key/tokens before returning so subsequent beginStreaming() / PKT_HDR_MODE
    // writes and immediate client ENet CONNECTs never race with session_.configure().
    while (running_.load(std::memory_order_acquire) &&
           !stopRequested_.load(std::memory_order_acquire) &&
           configAppliedCount_.load(std::memory_order_acquire) < target) {
        std::this_thread::yield();
    }
}

bool GameStreamControlServer::start(const std::string& bindHost, uint16_t port) {
    stop();
    netInit();
    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) { return false; }

    netDisableUdpConnReset(sock);
    netSetNonBlocking(sock, true);

    const int sendBufBytes = 256 * 1024;
    ::setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sendBufBytes),
                 sizeof(sendBufBytes));
    const int dscpControl = 0xB8; // EF low-latency control/haptics DSCP
    ::setsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&dscpControl),
                 sizeof(dscpControl));
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE) && defined(NET_SERVICE_TYPE_VO)
    const int serviceType = NET_SERVICE_TYPE_VO;
    ::setsockopt(sock, SOL_SOCKET, SO_NET_SERVICE_TYPE, reinterpret_cast<const char*>(&serviceType),
                 sizeof(serviceType));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bindHost.empty() || bindHost == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, bindHost.c_str(), &addr.sin_addr) != 1) {
        closesocket(sock);
        return false;
    }
    if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(sock);
        return false;
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0) {
        closesocket(sock);
        return false;
    }

#ifdef _WIN32
    HANDLE we = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    WSAEVENT se = ::WSACreateEvent();
    if (se != WSA_INVALID_EVENT) { ::WSAEventSelect(sock, se, FD_READ); }
    transport_->wakeEvent.store(we, std::memory_order_release);
    transport_->sockEvent.store(se == WSA_INVALID_EVENT ? nullptr : se, std::memory_order_release);
#else
    int fds[2] = {-1, -1};
    if (::pipe(fds) == 0) {
        for (int fd : fds) {
            const int fl = ::fcntl(fd, F_GETFL, 0);
            if (fl >= 0) {
                const uint32_t nextFl = bits::asUint32(fl) | bits::asUint32(O_NONBLOCK);
                (void)::fcntl(fd, F_SETFL, bits::asInt32(nextFl));
            }
            const int fdFl = ::fcntl(fd, F_GETFD, 0);
            if (fdFl >= 0) {
                const uint32_t nextFdFl = bits::asUint32(fdFl) | bits::asUint32(FD_CLOEXEC);
                (void)::fcntl(fd, F_SETFD, bits::asInt32(nextFdFl));
            }
        }
        transport_->wakePipeRead.store(fds[0], std::memory_order_release);
        transport_->wakePipeWrite.store(fds[1], std::memory_order_release);
    }
#endif

    drainPendingConfigs();
    transport_->udpSock.store(static_cast<intptr_t>(sock), std::memory_order_release);
    boundPort_.store(ntohs(bound.sin_port), std::memory_order_release);
    transport_->hasPeer.store(false, std::memory_order_release);
    session_.setPacketSink(&GameStreamControlServer::udpSinkThunk, transport_.get());
    session_.setWakeCallback(&GameStreamControlServer::wakeThunk, transport_.get());

    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { runLoop(); });
    return true;
}

void GameStreamControlServer::stop() {
    stopRequested_.store(true, std::memory_order_release);
    wakeLoop();
    if (worker_.joinable()) { worker_.join(); }
    session_.clearWakeCallback();
    session_.setPacketSink(nullptr, nullptr);
    const auto fd = transport_->udpSock.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) { closesocket(static_cast<SOCKET>(fd)); }
#ifdef _WIN32
    if (void* const we = transport_->wakeEvent.exchange(nullptr, std::memory_order_acq_rel);
        we != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(we));
    }
    if (void* const se = transport_->sockEvent.exchange(nullptr, std::memory_order_acq_rel);
        se != nullptr) {
        ::WSACloseEvent(static_cast<WSAEVENT>(se));
    }
#else
    const int rfd = transport_->wakePipeRead.exchange(-1, std::memory_order_acq_rel);
    const int wfd = transport_->wakePipeWrite.exchange(-1, std::memory_order_acq_rel);
    if (rfd >= 0) { ::close(rfd); }
    if (wfd >= 0) { ::close(wfd); }
#endif
    boundPort_.store(0U, std::memory_order_release);
    transport_->hasPeer.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

void GameStreamControlServer::runLoop() {
    const ScopedThreadRole role(ThreadRole::GameStreamControl);
    const HotThreadPriority hotPriority(L"Games");

    std::array<uint8_t, 1500> rxBuf{};
    while (!stopRequested_.load(std::memory_order_acquire)) {
        drainPendingConfigs();

        const auto fd = transport_->udpSock.load(std::memory_order_acquire);
        if (fd < 0) { break; }

#ifdef _WIN32
        void* const se = transport_->sockEvent.load(std::memory_order_acquire);
        void* const we = transport_->wakeEvent.load(std::memory_order_acquire);
        if (se != nullptr && we != nullptr) {
            WSAEVENT events[2] = {static_cast<WSAEVENT>(se), static_cast<WSAEVENT>(we)};
            ::WSAWaitForMultipleEvents(2U, events, FALSE, 1U, FALSE);
            WSANETWORKEVENTS netEvents{};
            ::WSAEnumNetworkEvents(static_cast<SOCKET>(fd), static_cast<WSAEVENT>(se), &netEvents);
        } else {
            WSAPOLLFD pfd{};
            pfd.fd = static_cast<SOCKET>(fd);
            pfd.events = POLLIN;
            ::WSAPoll(&pfd, 1U, 1);
        }
#else
        const int rfd = transport_->wakePipeRead.load(std::memory_order_acquire);
        pollfd pfds[2]{};
        pfds[0].fd = static_cast<int>(fd);
        pfds[0].events = POLLIN;
        nfds_t nfds = 1U;
        if (rfd >= 0) {
            pfds[1].fd = rfd;
            pfds[1].events = POLLIN;
            nfds = 2U;
        }
        ::poll(pfds, nfds, 1); // 1 ms ceiling; instant wakeup on outbound/config push
        if (nfds == 2U && (static_cast<unsigned int>(pfds[1].revents) &
                           static_cast<unsigned int>(POLLIN)) != 0U) {
            std::array<uint8_t, 64> drain{};
            while (::read(rfd, drain.data(), drain.size()) > 0) {}
        }
#endif

        drainPendingConfigs();

        // Drain all available incoming ENet datagrams without locking or allocating.
        for (;;) {
            sockaddr_in src{};
            socklen_t srcLen = sizeof(src);
            const int n = ::recvfrom(static_cast<SOCKET>(fd), reinterpret_cast<char*>(rxBuf.data()),
                                     static_cast<int>(rxBuf.size()), 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
            if (n <= 0) { break; }
            if (static_cast<size_t>(srcLen) <= sizeof(transport_->peerAddrStorage)) {
                std::memcpy(transport_->peerAddrStorage.data(), &src, static_cast<size_t>(srcLen));
                transport_->peerAddrLen = static_cast<uint32_t>(srcLen);
                transport_->hasPeer.store(true, std::memory_order_release);
            }
            session_.handleEnetDatagram(rxBuf.data(), static_cast<size_t>(n));
        }

        // Immediately drain outbound haptics / adaptive triggers / HDR metadata
        // once an active ENet peer has completed the session handshake.
        if (transport_->hasPeer.load(std::memory_order_acquire) && session_.isEnetConnected()) {
            session_.drainOutbound();
        }
    }
}

} // namespace satellite::gamestream
