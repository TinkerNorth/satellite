// SPDX-License-Identifier: LGPL-3.0-or-later

// The media lane's socket on every platform's sockets API.
#pragma once

#include "core/screen/media_socket_port.h"
#include "net/net_compat.h"
#include "net/receive_wake.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace satellite::screen {

class UdpMediaSocket final : public IMediaSocket {
  public:
    UdpMediaSocket() = default;
    ~UdpMediaSocket() override { UdpMediaSocket::close(); }
    UdpMediaSocket(const UdpMediaSocket&) = delete;
    UdpMediaSocket& operator=(const UdpMediaSocket&) = delete;

    bool open(uint16_t port, std::string& error) override;
    uint16_t port() const noexcept override { return port_.load(std::memory_order_acquire); }
    void stopReceiving() override;
    void close() override;
    ReceiveOutcome receive(std::span<uint8_t> into, IncomingDatagram& out) noexcept override;
    SendOutcome send(std::span<const OutgoingDatagram> run) noexcept override;
    bool waitForRoom(std::chrono::microseconds limit) noexcept override;
    std::optional<size_t> unsentBytes() const noexcept override;
    // The whole socket is marked when it opens, except on Windows, where IP_TOS does
    // nothing and marking is asked for by destination, from the system's quality-of-service
    // interface. That is not done, so a PC with Windows sends unmarked.
    void setDestinations(std::span<const MediaAddress> /*to*/) override {}
    void setSendBuffer(size_t bytes) noexcept override;
    size_t sendBufferBytes() const noexcept override {
        return sendBuffer_.load(std::memory_order_relaxed);
    }

  private:
    enum class SendOne : uint8_t { Sent, Failed, Full };
    SendOne sendOne(const OutgoingDatagram& datagram) noexcept;

    SOCKET socket_ = INVALID_SOCKET;
    std::atomic<uint16_t> port_{0};
    std::atomic<bool> closing_{false};
    std::atomic<size_t> sendBuffer_{0};
    bool outOfBuffers_ = false; // the send thread's own
    ReceiveWake wake_;
    uint32_t errorsInARow_ = 0; // the receive thread's own
};

} // namespace satellite::screen
