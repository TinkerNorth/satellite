// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "core/ports.h"
#include "net/net_compat.h"

#include <atomic>

class ClientAdapter : public IClientPort, public IScreenNoticePort {
  public:
    // Borrows the receiver's UDP socket; call after bind.
    void setSocket(SOCKET sock);

    void updateClientAddr(uint32_t token, const std::string& ip, uint16_t port) override;
    void removeClientAddr(uint32_t token) override;

    void sendHeartbeatAck(const SessionEndpoint& to, bool backendAvailable,
                          uint8_t totalActiveControllers, uint16_t epoch,
                          uint16_t activeBitmap) override;
    void sendSessionClose(const Connection& conn, uint8_t reason) override;
    void sendRumble(const Connection& conn, uint8_t ctrlIdx, const RumbleReport& report) override;
    void sendTriggerEffects(const Connection& conn, uint8_t ctrlIdx,
                            const TriggerEffectsReport& report) override;
    void sendPlayerLeds(const Connection& conn, uint8_t ctrlIdx, uint8_t ledMask) override;
    void sendSpeakerAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                          const uint8_t* opus, size_t opusLen) override;
    void sendHapticAudio(const SessionEndpoint& to, uint8_t ctrlIdx, uint16_t seq,
                         const uint8_t* opus, size_t opusLen) override;
    void sendMicLed(const Connection& conn, uint8_t ctrlIdx, uint8_t state) override;
    void sendPointerRefused(const SessionEndpoint& to, uint8_t state) override;
    void sendScreenState(const SessionEndpoint& to, uint32_t screenEpoch) override;
    void sendLightbar(const Connection& conn, uint8_t ctrlIdx, uint8_t r, uint8_t g,
                      uint8_t b) override;

  private:
    std::atomic<SOCKET> sock_{INVALID_SOCKET};

    void sendEncryptedPacket(const Connection& conn, const uint8_t* inner, size_t innerLen);
    void sendSealed(uint32_t token, const uint8_t* key, HotSlot& slot, const uint8_t* inner,
                    size_t innerLen);
    void sealAndSend(uint32_t token, const uint8_t* key, HotSlot& slot, const uint8_t* inner,
                     size_t innerLen);
    void sendDeferredAck(uint32_t token, const uint8_t* key, HotSlot& slot);
    void sendDeferredScreen(uint32_t token, const uint8_t* key, HotSlot& slot);
    void releaseGate(uint32_t token, const uint8_t* key, HotSlot& slot);
    // Shared body of the outbound audio lanes (speaker, haptics).
    void sendAudioMessage(const SessionEndpoint& to, uint16_t msgType, uint8_t ctrlIdx,
                          uint16_t seq, const uint8_t* opus, size_t opusLen);
};
