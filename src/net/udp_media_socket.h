// SPDX-License-Identifier: LGPL-3.0-or-later

// The media lane's socket on every platform's sockets API.
#pragma once

#include "core/ports.h"
#include "core/screen/media_socket_port.h"
#include "net/net_compat.h"
#include "net/receive_wake.h"

#ifdef _WIN32
#include <mswsock.h>
#include <memory>
#endif

#include <atomic>
#include <cstdint>
#include <string>

namespace satellite::screen {

#if defined(_WIN32) || defined(__linux__)
struct UdpSendRun;
#endif

class UdpMediaSocket final : public IMediaSocket {
  public:
    explicit UdpMediaSocket(ILogPort* log = nullptr) noexcept;
    ~UdpMediaSocket() override;
    UdpMediaSocket(const UdpMediaSocket&) = delete;
    UdpMediaSocket& operator=(const UdpMediaSocket&) = delete;

    bool open(uint16_t port, std::string& error) override;
    uint16_t port() const noexcept override { return port_.load(std::memory_order_acquire); }
    void stopReceiving() override;
    void close() override;
    ReceiveOutcome receive(std::span<uint8_t> into, IncomingDatagram& out) noexcept override;
    SendOutcome send(std::span<const OutgoingDatagram> run) noexcept override;
    bool waitForRoom(std::chrono::microseconds limit) noexcept override;
    void setDestinations(std::span<const MediaAddress> to) override;
    void setSendBuffer(size_t bytes) noexcept override;
    size_t sendBufferBytes() const noexcept override {
        return sendBuffer_.load(std::memory_order_relaxed);
    }

  private:
#ifndef __linux__
    enum class SendOne : uint8_t { Sent, Failed, Full };
    SendOne sendOne(const OutgoingDatagram& datagram) noexcept;
#endif

#ifdef _WIN32
    enum class UsoResult : uint8_t { Sent, Full, Unsupported };
    struct QwaveState;

    void probeUso() noexcept;
    UsoResult sendBatchUso(std::span<const OutgoingDatagram> batchRun,
                           const UdpSendRun& batch) noexcept;
    void clearQwaveFlows() noexcept;
    void noteOnce(bool& logged, LogLevel level, const std::string& message);

    ILogPort* log_ = nullptr;
    LPFN_WSASENDMSG wsaSendMsg_ = nullptr;
    bool usoEnabled_ = false; // set in open(), read/cleared on the send thread
    std::unique_ptr<QwaveState> qwave_;
#endif

#ifdef __linux__
    enum class GsoResult : uint8_t { Sent, Full, Unsupported };
    GsoResult sendBatchGso(std::span<const OutgoingDatagram> batchRun,
                           const UdpSendRun& batch) noexcept;
    bool gsoEnabled_ = true; // cleared permanently if kernel/NIC rejects UDP_SEGMENT
#endif

    SOCKET socket_ = INVALID_SOCKET;
    std::atomic<uint16_t> port_{0};
    std::atomic<bool> closing_{false};
    std::atomic<size_t> sendBuffer_{0};
    bool outOfBuffers_ = false; // the send thread's own
    ReceiveWake wake_;
    uint32_t errorsInARow_ = 0; // the receive thread's own
};

} // namespace satellite::screen
