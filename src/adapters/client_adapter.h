// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "core/mpsc_queue.h"
#include "core/ports.h"
#include "net/net_compat.h"
#include "core/sys/timed_wake.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

class ClientAdapter final : public IClientTransport {
  public:
    ClientAdapter();
    ~ClientAdapter() override;

    ClientAdapter(const ClientAdapter&) = delete;
    ClientAdapter& operator=(const ClientAdapter&) = delete;

    // Composition view for screen-epoch notices (avoids multiple inheritance across
    // IClientTransport + IScreenNoticePort; zero heap allocation).
    IScreenNoticePort& screenNoticePort() noexcept { return screenNoticePort_; }

    // Borrows the receiver's UDP socket; call after bind.
    void setSocket(SOCKET sock);
    void setSocketHandle(intptr_t handle) override { setSocket(static_cast<SOCKET>(handle)); }

    // Waits briefly until queued outbound datagrams (e.g. MSG_SESSION_CLOSE)
    // have been sent by the dedicated TX thread before closing the socket.
    void flush() noexcept override;

    uint64_t txDispatchedCount() const noexcept {
        return dispatched_.load(std::memory_order_acquire);
    }

    void updateClientAddr(uint32_t token, const std::string& ip, uint16_t port) override;
    void removeClientAddr(uint32_t token) override;

    void sendHeartbeatAck(const SessionEndpoint& to, bool backendAvailable,
                          uint8_t totalActiveControllers, uint16_t epoch,
                          uint16_t activeBitmap) override;
    void sendSessionClose(const Connection& conn, uint8_t reason) override;
    void sendRumble(const Connection& conn, uint8_t ctrlIdx, const RumbleReport& report) override;
    void sendRumbleEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                            const RumbleReport& report) override;
    void sendTriggerEffects(const Connection& conn, uint8_t ctrlIdx,
                            const TriggerEffectsReport& report) override;
    void sendTriggerEffectsEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                    const TriggerEffectsReport& report) override;
    void sendPlayerLeds(const Connection& conn, uint8_t ctrlIdx, uint8_t ledMask) override;
    void sendPlayerLedsEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx,
                                uint8_t ledMask) override;
    void sendSpeakerAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                          const uint8_t* opus, size_t opusLen) override;
    void sendHapticAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                         const uint8_t* opus, size_t opusLen) override;
    void sendMicLed(const Connection& conn, uint8_t ctrlIdx, uint8_t state) override;
    void sendMicLedEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx, uint8_t state) override;
    void sendPointerRefused(const SessionEndpoint& to, uint8_t state) override;
    void sendSessionMode(const SessionEndpoint& to, const SessionModeMessage& msg) override;
    void sendScreenState(const SessionEndpoint& to, uint32_t screenEpoch);
    void sendLightbar(const Connection& conn, uint8_t ctrlIdx, uint8_t r, uint8_t g,
                      uint8_t b) override;
    void sendLightbarEndpoint(const SessionEndpoint& to, uint8_t ctrlIdx, uint8_t r, uint8_t g,
                              uint8_t b) override;

  private:
    static constexpr size_t MAX_CONTROL_INNER_BYTES = 40;
    static constexpr size_t CONTROL_QUEUE_CAPACITY = 8192;
    static constexpr size_t AUDIO_QUEUE_CAPACITY = 256;
    static constexpr size_t TOKEN_TABLE_SLOTS = static_cast<size_t>(MAX_SESSIONS) * 2U;

    struct ControlTxMsg {
        uint32_t token = 0;
        std::array<uint8_t, CRYPTO_KEY_SIZE> key{};
        uint64_t clientAddr = 0;
        uint16_t len = 0;
        std::array<uint8_t, MAX_CONTROL_INNER_BYTES> inner{};
    };

    struct AudioTxMsg {
        uint32_t token = 0;
        std::array<uint8_t, CRYPTO_KEY_SIZE> key{};
        uint64_t clientAddr = 0;
        uint16_t len = 0;
        std::array<uint8_t, static_cast<size_t>(MAX_INNER_MESSAGE_BYTES)> inner{};
    };

    struct TxQueues {
        satellite::MpscQueue<ControlTxMsg, CONTROL_QUEUE_CAPACITY> control;
        satellite::MpscQueue<AudioTxMsg, AUDIO_QUEUE_CAPACITY> audio;
    };

    struct TokenCounter {
        uint32_t token = 0;
        uint32_t counter = 0;
        uint64_t lastUsed = 0;
    };

    class ScreenNoticeBridge final : public IScreenNoticePort {
      public:
        explicit ScreenNoticeBridge(ClientAdapter& owner) noexcept : owner_(owner) {}
        void sendScreenState(const SessionEndpoint& to, uint32_t screenEpoch) override {
            owner_.sendScreenState(to, screenEpoch);
        }

      private:
        ClientAdapter& owner_;
    };

    void txLoop();
    uint32_t nextCounterForToken(uint32_t token) noexcept;
    void sealAndSendOnTxThread(uint32_t token, const uint8_t* key, uint64_t clientAddr,
                               const uint8_t* inner, size_t innerLen);
    void enqueueControl(uint32_t token, const uint8_t* key, const HotSlot* slot,
                        const uint8_t* inner, size_t innerLen) noexcept;
    void enqueueAudio(uint32_t token, const uint8_t* key, const HotSlot* slot, const uint8_t* inner,
                      size_t innerLen) noexcept;
    void sendRumblePayload(uint32_t token, const uint8_t* key, const HotSlot* slot, uint8_t ctrlIdx,
                           const RumbleReport& report) noexcept;
    // Shared body of the outbound audio lanes (speaker, haptics).
    void sendAudioMessage(const SessionEndpoint& to, uint16_t msgType, uint8_t ctrlIdx,
                          uint16_t seq, const uint8_t* opus, size_t opusLen);

    std::atomic<SOCKET> sock_{INVALID_SOCKET};
    std::unique_ptr<TxQueues> queues_;
    satellite::TimedWake wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> sending_{false};
    std::atomic<uint64_t> dispatched_{0};
    std::array<TokenCounter, TOKEN_TABLE_SLOTS> counters_{};
    uint64_t counterClock_ = 0;
    ScreenNoticeBridge screenNoticePort_{*this};
    std::thread txThread_;
};
