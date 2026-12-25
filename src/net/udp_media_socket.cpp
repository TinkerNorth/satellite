// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/udp_media_socket.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <thread>

#ifndef _WIN32
#include <poll.h>
#endif

namespace satellite::screen {

namespace {

#ifndef _WIN32
// DSCP AF41 (34) << 2: Wi-Fi maps it to its video class.
constexpr int TOS_VIDEO = 0x88;
#endif
// What a stream has room for until its rate says otherwise.
constexpr size_t FIRST_SEND_BUFFER_BYTES = size_t{128} * 1024;
constexpr int RECEIVE_BUFFER_BYTES = 1024 * 1024;

constexpr uint32_t ERRORS_BEFORE_BACK_OFF = 16;
constexpr auto ERROR_BACK_OFF = std::chrono::milliseconds(10);
// A system whose network card is behind says so and calls the socket writable all the
// same, so there is nothing to wait on.
constexpr auto OUT_OF_BUFFERS_WAIT = std::chrono::microseconds(500);

bool setOption(SOCKET sock, int level, int name, int value) {
    return setsockopt(sock, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
}

int lastSocketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// A viewer behind a tunnel must learn that its path is small from datagrams that
// vanish, never from fragments, which cost a whole datagram for each one lost.
bool forbidFragments(SOCKET sock) {
#ifdef _WIN32
    return setOption(sock, IPPROTO_IP, IP_DONTFRAGMENT, 1);
#elif defined(__APPLE__)
    return setOption(sock, IPPROTO_IP, IP_DONTFRAG, 1);
#else
    // PROBE sets the flag and leaves out the kernel's remembered path size, which
    // would refuse the probes that find out whether the path grew.
    return setOption(sock, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_PROBE);
#endif
}

sockaddr_in socketAddress(const MediaAddress& address) {
    sockaddr_in out{};
    out.sin_family = AF_INET;
    out.sin_addr.s_addr = address.ipv4;
    out.sin_port = htons(address.port);
    return out;
}

} // namespace

bool UdpMediaSocket::open(uint16_t port, std::string& error) {
    close();
    const auto failed = [&](const char* step) {
        error = std::string(step) + " failed with error " + std::to_string(lastSocketError());
        if (socket_ != INVALID_SOCKET) closesocket(socket_);
        socket_ = INVALID_SOCKET;
        return false;
    };
    socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_ == INVALID_SOCKET) return failed("socket");
    if (!netClaimPortAlone(socket_)) return failed("exclusive use");
    netDisableUdpConnReset(socket_);
    sockaddr_in address = socketAddress({INADDR_ANY, port});
    if (bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        return failed("bind");
    }
    if (!forbidFragments(socket_)) return failed("don't-fragment");
    // Best effort, both: nothing on the lane depends on the class or on the room.
#ifndef _WIN32
    setOption(socket_, IPPROTO_IP, IP_TOS, TOS_VIDEO); // see setDestinations
#endif
    setOption(socket_, SOL_SOCKET, SO_RCVBUF, RECEIVE_BUFFER_BYTES);
    setSendBuffer(FIRST_SEND_BUFFER_BYTES);
#ifdef _WIN32
    // There is no flag for one call. receive() waits for a datagram by itself.
    if (!netSetNonBlocking(socket_, true)) return failed("non-blocking");
#endif
    socklen_t length = sizeof(address);
    if (getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return failed("getsockname");
    }
    closing_.store(false, std::memory_order_seq_cst);
    errorsInARow_ = 0;
    outOfBuffers_ = false;
    wake_.arm(socket_, ntohs(address.sin_port));
    port_.store(ntohs(address.sin_port), std::memory_order_release);
    return true;
}

void UdpMediaSocket::stopReceiving() {
    closing_.store(true, std::memory_order_seq_cst);
    if (port() != 0) wake_.wake();
}

void UdpMediaSocket::close() {
    port_.store(0, std::memory_order_release);
    sendBuffer_.store(0, std::memory_order_relaxed);
    wake_.disarm();
    if (socket_ != INVALID_SOCKET) closesocket(socket_);
    socket_ = INVALID_SOCKET;
}

ReceiveOutcome UdpMediaSocket::receive(std::span<uint8_t> into, IncomingDatagram& out) noexcept {
    sockaddr_in from{};
    socklen_t length = sizeof(from);
    const auto received =
        recvfrom(socket_, reinterpret_cast<char*>(into.data()), static_cast<int>(into.size()), 0,
                 reinterpret_cast<sockaddr*>(&from), &length);
    if (closing_.load(std::memory_order_seq_cst)) {
        // stopReceiving waits for this, and this thread touches the socket no more.
        wake_.leave();
        return ReceiveOutcome::Closing;
    }
    if (received >= 0) {
        errorsInARow_ = 0;
        out.from = {from.sin_addr.s_addr, ntohs(from.sin_port)};
        out.bytes = static_cast<size_t>(received);
        return ReceiveOutcome::Datagram;
    }
#ifdef _WIN32
    if (lastSocketError() == WSAEWOULDBLOCK) {
        WSAPOLLFD waited{socket_, POLLRDNORM, 0};
        if (WSAPoll(&waited, 1, -1) != SOCKET_ERROR) {
            errorsInARow_ = 0;
            return ReceiveOutcome::Nothing;
        }
    }
#endif
    // A socket that only fails must not turn this thread into a spinning one.
    if (++errorsInARow_ > ERRORS_BEFORE_BACK_OFF) std::this_thread::sleep_for(ERROR_BACK_OFF);
    return ReceiveOutcome::Nothing;
}

#ifndef __linux__
UdpMediaSocket::SendOne UdpMediaSocket::sendOne(const OutgoingDatagram& datagram) noexcept {
    const sockaddr_in to = socketAddress(datagram.to);
#ifdef _WIN32
    constexpr int FLAGS = 0;
#else
    constexpr int FLAGS = MSG_DONTWAIT;
#endif
    const auto sent = sendto(socket_, reinterpret_cast<const char*>(datagram.bytes.data()),
                             static_cast<int>(datagram.bytes.size()), FLAGS,
                             reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    if (sent >= 0) return SendOne::Sent;
    const int error = lastSocketError();
#ifdef _WIN32
    const bool full = error == WSAEWOULDBLOCK;
    outOfBuffers_ = error == WSAENOBUFS;
#else
    const bool full = error == EAGAIN || error == EWOULDBLOCK;
    outOfBuffers_ = error == ENOBUFS;
#endif
    return full || outOfBuffers_ ? SendOne::Full : SendOne::Failed;
}
#endif

SendOutcome UdpMediaSocket::send(std::span<const OutgoingDatagram> run) noexcept {
    SendOutcome out;
#ifdef __linux__
    constexpr size_t BATCH = 32;
    std::array<mmsghdr, BATCH> headers{};
    std::array<iovec, BATCH> iovs{};
    std::array<sockaddr_in, BATCH> addrs{};
    size_t offset = 0;
    while (offset < run.size()) {
        const size_t count = std::min(BATCH, run.size() - offset);
        for (size_t i = 0; i < count; i++) {
            const OutgoingDatagram& datagram = run[offset + i];
            addrs[i] = socketAddress(datagram.to);
            iovs[i].iov_base = const_cast<uint8_t*>(datagram.bytes.data());
            iovs[i].iov_len = datagram.bytes.size();
            headers[i] = {};
            headers[i].msg_hdr.msg_name = &addrs[i];
            headers[i].msg_hdr.msg_namelen = sizeof(addrs[i]);
            headers[i].msg_hdr.msg_iov = &iovs[i];
            headers[i].msg_hdr.msg_iovlen = 1;
        }
        const int sent =
            sendmmsg(socket_, headers.data(), static_cast<unsigned int>(count), MSG_DONTWAIT);
        if (sent > 0) {
            out.taken += static_cast<size_t>(sent);
            offset += static_cast<size_t>(sent);
            continue;
        }
        if (sent == 0) {
            out.full = true;
            break;
        }
        const int error = errno;
        if (error == EINTR) continue;
        const bool full = error == EAGAIN || error == EWOULDBLOCK;
        outOfBuffers_ = error == ENOBUFS;
        if (full || outOfBuffers_) {
            out.full = true;
            break;
        }
        out.failed++;
        out.taken++;
        offset++;
    }
#else
    for (const OutgoingDatagram& datagram : run) {
        const SendOne one = sendOne(datagram);
        if (one == SendOne::Full) {
            out.full = true;
            break;
        }
        if (one == SendOne::Failed) out.failed++;
        out.taken++;
    }
#endif
    return out;
}

bool UdpMediaSocket::waitForRoom(std::chrono::microseconds limit) noexcept {
    if (outOfBuffers_) {
        outOfBuffers_ = false;
        if (limit <= std::chrono::microseconds::zero()) return false;
        std::this_thread::sleep_for(std::min(limit, OUT_OF_BUFFERS_WAIT));
        return true;
    }
    const auto ms = static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(limit).count());
#ifdef _WIN32
    WSAPOLLFD waited{socket_, POLLWRNORM, 0};
    return WSAPoll(&waited, 1, ms) > 0;
#else
    pollfd waited{socket_, POLLOUT, 0};
    return poll(&waited, 1, ms) > 0;
#endif
}

void UdpMediaSocket::setSendBuffer(size_t bytes) noexcept {
    size_t room = std::min(bytes, static_cast<size_t>(std::numeric_limits<int>::max()));
    // One that caps the size by refusing is asked for less until it agrees.
    while (!setOption(socket_, SOL_SOCKET, SO_SNDBUF, static_cast<int>(room)) &&
           room > FIRST_SEND_BUFFER_BYTES) {
        room /= 2;
    }
    int granted = 0;
    socklen_t length = sizeof(granted);
    if (getsockopt(socket_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&granted), &length) ==
            0 &&
        granted > 0) {
        sendBuffer_.store(static_cast<size_t>(granted), std::memory_order_relaxed);
    }
}

} // namespace satellite::screen
