// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/udp_media_socket.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace satellite::screen {

namespace {

// DSCP AF41 (34) << 2: Wi-Fi maps it to its video class.
constexpr int TOS_VIDEO = 0x88;
// A 4K keyframe is a megabyte or two, and it is offered in one burst. A system
// that caps the size is asked for less until it agrees.
constexpr int SEND_BUFFER_BYTES = 8 * 1024 * 1024;
constexpr int SMALLEST_SEND_BUFFER_BYTES = 256 * 1024;
constexpr int RECEIVE_BUFFER_BYTES = 1024 * 1024;

constexpr uint32_t ERRORS_BEFORE_BACK_OFF = 16;
constexpr auto ERROR_BACK_OFF = std::chrono::milliseconds(10);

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
    setOption(socket_, IPPROTO_IP, IP_TOS, TOS_VIDEO);
    setOption(socket_, SOL_SOCKET, SO_RCVBUF, RECEIVE_BUFFER_BYTES);
    int room = SEND_BUFFER_BYTES;
    while (!setOption(socket_, SOL_SOCKET, SO_SNDBUF, room) && room > SMALLEST_SEND_BUFFER_BYTES) {
        room /= 2;
    }
    socklen_t length = sizeof(address);
    if (getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return failed("getsockname");
    }
    closing_.store(false, std::memory_order_seq_cst);
    errorsInARow_ = 0;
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
        wake_.disarm();
        return ReceiveOutcome::Closing;
    }
    if (received >= 0) {
        errorsInARow_ = 0;
        out.from = {from.sin_addr.s_addr, ntohs(from.sin_port)};
        out.bytes = static_cast<size_t>(received);
        return ReceiveOutcome::Datagram;
    }
    // A socket that only fails must not turn this thread into a spinning one.
    if (++errorsInARow_ > ERRORS_BEFORE_BACK_OFF) std::this_thread::sleep_for(ERROR_BACK_OFF);
    return ReceiveOutcome::Nothing;
}

UdpMediaSocket::SendOne UdpMediaSocket::sendOne(const OutgoingDatagram& datagram) const noexcept {
    const sockaddr_in to = socketAddress(datagram.to);
#ifdef _WIN32
    // Left blocking: a Windows socket copies what it is given and returns, and a
    // full one waits for room, which is what the caller would do.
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
    const bool full = error == WSAEWOULDBLOCK || error == WSAENOBUFS;
#else
    const bool full = error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS;
#endif
    return full ? SendOne::Full : SendOne::Failed;
}

SendOutcome UdpMediaSocket::send(std::span<const OutgoingDatagram> run) noexcept {
    SendOutcome out;
    for (const OutgoingDatagram& datagram : run) {
        const SendOne one = sendOne(datagram);
        if (one == SendOne::Full) {
            out.full = true;
            break;
        }
        if (one == SendOne::Failed) out.failed++;
        out.taken++;
    }
    return out;
}

} // namespace satellite::screen
