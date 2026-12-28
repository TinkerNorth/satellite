// SPDX-License-Identifier: LGPL-3.0-or-later

// Zero-lock, zero-steady-state-allocation Control UDP (47999) server:
//   - Clean-room ENet UDP framing (Connect / VerifyConnect / Ack / Reliable /
//     Unreliable / Ping / Disconnect) serviced on a 1 ms wake loop
//   - SS_ENC_CONTROL_V2 AES-128-GCM using pre-allocated EVP_CIPHER_CTX
//     (supports both 12-byte Sunshine V2 IV and 16-byte Wolf compat IV)
//   - Full input decoding (gamepad, arrival, touchpad, motion, battery,
//     keyboard, UTF-8, rel/abs mouse, buttons, V/H scroll, touch, pen, clipboard)
//     gated by lock-free atomic per-client Apollo permissions
//   - Lock-free MPSC outbound feedback queue (rumble, trigger rumble, motion
//     state, RGB LED, DualSense adaptive triggers 0x5503, player LEDs 0x5504,
//     HDR10 mode + metadata 0x010E, Apollo clipboard, termination 0x0109)
#pragma once

#include "core/mpsc_queue.h"
#include "gamestream/gs_types.h"
#include "gamestream/gs_video_sender.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace satellite::gamestream {

// ── Clean-room ENet wire constants ───────────────────────────────────────────
inline constexpr uint16_t ENET_HEADER_FLAG_SENT_TIME = 0x8000U;
inline constexpr uint16_t ENET_PEER_ID_UNALLOCATED = 0x0FFFU;
inline constexpr uint8_t ENET_CMD_MASK = 0x0FU;
inline constexpr uint8_t ENET_CMD_FLAG_ACKNOWLEDGE = 0x80U;

inline constexpr uint8_t ENET_CMD_ACKNOWLEDGE = 1U;
inline constexpr uint8_t ENET_CMD_CONNECT = 2U;
inline constexpr uint8_t ENET_CMD_VERIFY_CONNECT = 3U;
inline constexpr uint8_t ENET_CMD_DISCONNECT = 4U;
inline constexpr uint8_t ENET_CMD_PING = 5U;
inline constexpr uint8_t ENET_CMD_SEND_RELIABLE = 6U;
inline constexpr uint8_t ENET_CMD_SEND_UNRELIABLE = 7U;

// Standard GameStream ENet channel IDs.
inline constexpr uint8_t CTRL_CHANNEL_GENERIC = 0x00U;
inline constexpr uint8_t CTRL_CHANNEL_URGENT = 0x01U;
inline constexpr uint8_t CTRL_CHANNEL_KEYBOARD = 0x02U;
inline constexpr uint8_t CTRL_CHANNEL_MOUSE = 0x03U;
inline constexpr uint8_t CTRL_CHANNEL_PEN = 0x04U;
inline constexpr uint8_t CTRL_CHANNEL_TOUCH = 0x05U;
inline constexpr uint8_t CTRL_CHANNEL_UTF8 = 0x06U;

enum class ControlCipherMode : uint8_t {
    SunshineV2 = 0, // 12B IV = [seq LE u32]['C'|'H'][0x00 x 7]
    WolfCompat = 1, // 16B IV = [seq & 0xFF][0x00 x 15]
};

struct ControlSessionConfig {
    std::array<uint8_t, 16> riKey{};
    uint32_t connectData = 0U;
    uint32_t initialPermissions = PERM_ALL;
    bool encryptControl = true;
    ControlCipherMode preferredCipherMode = ControlCipherMode::SunshineV2;
};

// Pre-allocated AES-128-GCM control cipher (ZERO heap allocations on seal/open).
class ControlCipher {
  public:
    static constexpr size_t OVERHEAD_BYTES = 4U + 4U + 16U; // header(4) + seq(4) + tag(16)
    static constexpr size_t MAX_PLAINTEXT_BYTES = 1024U;

    ControlCipher();
    ~ControlCipher();
    ControlCipher(const ControlCipher&) = delete;
    ControlCipher& operator=(const ControlCipher&) = delete;

    bool setKey(const std::array<uint8_t, 16>& key) noexcept;

    size_t seal(uint32_t seq, char direction, ControlCipherMode mode, const uint8_t* plaintext,
                size_t ptLen, uint8_t* out, size_t outCap) noexcept;

    bool open(char direction, ControlCipherMode mode, const uint8_t* packet, size_t packetLen,
              uint8_t* out, size_t outCap, size_t& outLen, uint32_t& outSeq) noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Zero-lock, zero-alloc control protocol session processor (ENet + SS_ENC_CONTROL_V2
// + input/feedback dispatch). Callable synchronously in tests or driven by
// `GameStreamControlServer`'s 1 ms UDP loop.
class ControlSession {
  public:
    ControlSession(IGameStreamInputBridge* inputBridge, IGameStreamMediaBridge* mediaBridge,
                   GameStreamVideoSender* videoSender);

    bool configure(const ControlSessionConfig& config);
    void setPermissions(uint32_t permissions) noexcept {
        permissions_.value.store(permissions, std::memory_order_release);
    }
    uint32_t permissions() const noexcept {
        return permissions_.value.load(std::memory_order_acquire);
    }

    using WakeFn = void (*)(void*) noexcept;

    void setPacketSink(RawPacketSinkFn sink, void* user) noexcept;
    void setWakeCallback(WakeFn wake, void* user) noexcept;
    void clearWakeCallback() noexcept;

    // Hot path: handles one raw UDP datagram carrying an ENet packet. Zero allocs, zero locks!
    bool handleEnetDatagram(const uint8_t* data, size_t len) noexcept;

    // Hot path: handles one GameStream control packet (encrypted 0x0001 or plaintext).
    bool handleControlPacket(const uint8_t* data, size_t len) noexcept;

    // Hot path: lock-free SPSC outbound feedback pushers (callable from backend threads).
    bool queueRumble(const RumbleFeedback& fb) noexcept;
    bool queueTriggerRumble(const TriggerRumbleFeedback& fb) noexcept;
    bool queueMotionEventState(const MotionStateFeedback& fb) noexcept;
    bool queueRgbLed(const RgbLedFeedback& fb) noexcept;
    bool queueAdaptiveTriggers(const AdaptiveTriggerFeedback& fb) noexcept;
    bool queuePlayerLeds(const PlayerLedsFeedback& fb) noexcept;
    bool queueHdrMode(bool enabled, const HdrMetadata& meta) noexcept;
    bool queueClipboardSync(std::string_view utf8) noexcept;
    bool queueTermination(uint32_t reason = TERMINATE_REASON_GRACEFUL) noexcept;

    // Hot path: drains queued outbound packets, encrypts & wraps in ENet, and emits via sink.
    // Returns number of packets emitted. Zero allocs, zero locks!
    size_t drainOutbound() noexcept;

    // Status accessors (lock-free atomics).
    bool isEnetConnected() const noexcept { return enetConnected_.load(std::memory_order_acquire); }
    bool isTerminated() const noexcept { return terminated_.load(std::memory_order_acquire); }
    uint64_t pingCount() const noexcept { return pingCount_.load(std::memory_order_relaxed); }
    uint64_t droppedPermissionInputs() const noexcept {
        return droppedPermInputs_.load(std::memory_order_relaxed);
    }
    uint64_t outboundEnqueued() const noexcept { return outboundRing_.enqueued(); }
    ControlCipherMode activeCipherMode() const noexcept {
        return activeMode_.load(std::memory_order_acquire);
    }

  private:
    struct OutboundMsg {
        uint8_t channelId = CTRL_CHANNEL_GENERIC;
        bool reliable = true;
        uint16_t length = 0U;
        std::array<uint8_t, 512> payload{};
    };

    bool checkPermission(uint32_t perms, uint32_t required) noexcept;
    bool enqueueOutbound(const OutboundMsg& msg) noexcept;
    bool handlePlaintextControl(const uint8_t* data, size_t len) noexcept;
    bool handleInputData(const uint8_t* body, size_t bodyLen) noexcept;
    bool handleControllerInput(uint32_t inputType, const uint8_t* p, size_t pLen,
                               uint32_t perms) noexcept;
    bool handleKeyboardMouseInput(uint32_t inputType, const uint8_t* p, size_t pLen,
                                  uint32_t perms) noexcept;
    bool handleTouchPenClipboardInput(uint32_t inputType, const uint8_t* p, size_t pLen,
                                      uint32_t perms) noexcept;
    bool emitEnetFrame(uint8_t channelId, bool reliable, const uint8_t* payload,
                       size_t len) noexcept;
    void sendEnetAck(uint8_t channelId, uint16_t relSeq, uint16_t sentTime) noexcept;
    void sendEnetVerifyConnect(uint16_t clientPeerId, uint32_t connectId) noexcept;
    void emitRaw(const uint8_t* data, size_t len) noexcept;

    IGameStreamInputBridge* inputBridge_ = nullptr;
    IGameStreamMediaBridge* mediaBridge_ = nullptr;
    GameStreamVideoSender* videoSender_ = nullptr;

    ControlSessionConfig config_{};
    ControlCipher cipher_;

    struct PaddedPermissions {
        std::array<uint8_t, 64> pad{};
        std::atomic<uint32_t> value{PERM_ALL};
    };
    PaddedPermissions permissions_{};
    std::atomic<bool> enetConnected_{false};
    std::atomic<bool> terminated_{false};
    std::atomic<uint64_t> pingCount_{0U};
    std::atomic<uint64_t> droppedPermInputs_{0U};
    std::atomic<ControlCipherMode> activeMode_{ControlCipherMode::SunshineV2};
    std::atomic<bool> modeLocked_{false};

    uint16_t remotePeerId_ = 0U;
    uint16_t txReliableSeq_ = 1U;
    uint16_t txUnreliableSeq_ = 1U;
    uint32_t txEncSeq_ = 0U;

    std::atomic<RawPacketSinkFn> sinkFn_{nullptr};
    std::atomic<void*> sinkUser_{nullptr};
    std::atomic<uint32_t> sinkInFlight_{0U};
    std::atomic<WakeFn> wakeFn_{nullptr};
    std::atomic<void*> wakeUser_{nullptr};
    std::atomic<uint32_t> wakeInFlight_{0U};

    // Pre-allocated scratch buffers (zero heap allocations on hot path).
    std::array<uint8_t, 1500> decryptBuf_{};
    std::array<uint8_t, 1500> encryptBuf_{};
    std::array<uint8_t, 1500> enetTxBuf_{};
    std::array<uint8_t, 64> enetCtrlTxBuf_{};

    satellite::MpscQueue<OutboundMsg, 128> outboundRing_;
};

// Live UDP 47999 control server serviced on an event-driven 1 ms wake loop
// (never 150 ms sleep). All ControlSession::configure() calls execute on the
// loop thread via a lock-free MPSC queue.
class GameStreamControlServer {
  public:
    explicit GameStreamControlServer(ControlSession& session);
    ~GameStreamControlServer();
    GameStreamControlServer(const GameStreamControlServer&) = delete;
    GameStreamControlServer& operator=(const GameStreamControlServer&) = delete;

    bool start(const std::string& bindHost, uint16_t port);
    void stop();
    void enqueueConfigure(const ControlSessionConfig& config);

    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }

  private:
    static void udpSinkThunk(void* user, const uint8_t* data, size_t len) noexcept;
    static void wakeThunk(void* user) noexcept;
    void wakeLoop() noexcept;
    void drainPendingConfigs();
    void sendToPeer(const uint8_t* data, size_t len) noexcept;
    void runLoop();

    ControlSession& session_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<uint16_t> boundPort_{0};
    std::atomic<intptr_t> udpSock_{-1};
#ifdef _WIN32
    std::atomic<void*> wakeEvent_{nullptr};
    std::atomic<void*> sockEvent_{nullptr};
#else
    std::atomic<int> wakePipeRead_{-1};
    std::atomic<int> wakePipeWrite_{-1};
#endif
    std::atomic<bool> hasPeer_{false};
    std::array<uint64_t, 4> peerAddrStorage_{};
    uint32_t peerAddrLen_ = 0U;
    satellite::MpscQueue<ControlSessionConfig, 8> pendingConfigs_;
    std::atomic<uint64_t> configAppliedCount_{0U};
    std::thread worker_;
};

} // namespace satellite::gamestream
