// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/datagram_receiver.h"

#ifdef _WIN32

DatagramReceiver::DatagramReceiver(SOCKET sock, std::size_t capacity, unsigned timeoutMs)
    : sock_(sock), buf_(capacity), timeoutMs_(timeoutMs) {
    ov_.hEvent = WSACreateEvent();
    wakeEvent_ = WSACreateEvent();
}

DatagramReceiver::~DatagramReceiver() {
    if (pending_) {
        CancelIoEx(reinterpret_cast<HANDLE>(sock_), &ov_);
        WaitForSingleObject(ov_.hEvent, INFINITE);
    }
    if (ov_.hEvent != WSA_INVALID_EVENT) WSACloseEvent(ov_.hEvent);
    if (wakeEvent_ != WSA_INVALID_EVENT) WSACloseEvent(wakeEvent_);
}

bool DatagramReceiver::start() {
    WSAResetEvent(ov_.hEvent);
    WSABUF wb{static_cast<ULONG>(buf_.size()), reinterpret_cast<char*>(buf_.data())};
    flags_ = 0;
    fromLen_ = sizeof(from_);
    if (WSARecvFrom(sock_, &wb, 1, nullptr, &flags_, reinterpret_cast<sockaddr*>(&from_), &fromLen_,
                    &ov_, nullptr) == SOCKET_ERROR &&
        WSAGetLastError() != WSA_IO_PENDING) {
        return false;
    }
    pending_ = true;
    return true;
}

int DatagramReceiver::receive() { return receive(timeoutMs_); }

int DatagramReceiver::receive(unsigned timeoutMs) {
    if (ov_.hEvent == WSA_INVALID_EVENT) {
        netSleepMs(timeoutMs);
        return -1;
    }
    if (!pending_ && !start()) return -1;
    if (wakeEvent_ != WSA_INVALID_EVENT) {
        const WSAEVENT events[2] = {ov_.hEvent, wakeEvent_};
        const DWORD wait = WSAWaitForMultipleEvents(2, events, FALSE, timeoutMs, FALSE);
        if (wait == WSA_WAIT_EVENT_0 + 1) {
            WSAResetEvent(wakeEvent_);
            return -1;
        }
        if (wait != WSA_WAIT_EVENT_0) return -1;
    } else if (WaitForSingleObject(ov_.hEvent, timeoutMs) != WAIT_OBJECT_0) {
        return -1;
    }
    DWORD bytes = 0;
    DWORD flags = 0;
    const bool ok = WSAGetOverlappedResult(sock_, &ov_, &bytes, FALSE, &flags) != FALSE;
    if (!ok && WSAGetLastError() == WSA_IO_INCOMPLETE) return -1;
    pending_ = false;
    return ok ? static_cast<int>(bytes) : -1;
}

void DatagramReceiver::wake() {
    if (wakeEvent_ != WSA_INVALID_EVENT) WSASetEvent(wakeEvent_);
}

#else

#include "core/bits.h"

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace {

void configurePipeFd(int fd) {
    const int fdFlags = ::fcntl(fd, F_GETFD, 0);
    if (fdFlags >= 0) {
        ::fcntl(fd, F_SETFD,
                satellite::bits::asInt32(satellite::bits::asUint32(fdFlags) |
                                         satellite::bits::asUint32(FD_CLOEXEC)));
    }
    const int statusFlags = ::fcntl(fd, F_GETFL, 0);
    if (statusFlags >= 0) {
        ::fcntl(fd, F_SETFL,
                satellite::bits::asInt32(satellite::bits::asUint32(statusFlags) |
                                         satellite::bits::asUint32(O_NONBLOCK)));
    }
}

} // namespace

DatagramReceiver::DatagramReceiver(SOCKET sock, std::size_t capacity, unsigned timeoutMs)
    : sock_(sock), buf_(capacity), timeoutMs_(timeoutMs) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) == 0) {
        configurePipeFd(fds[0]);
        configurePipeFd(fds[1]);
        wakePipeRead_ = fds[0];
        wakePipeWrite_ = fds[1];
    }
}

DatagramReceiver::~DatagramReceiver() {
    if (wakePipeRead_ >= 0) ::close(wakePipeRead_);
    if (wakePipeWrite_ >= 0) ::close(wakePipeWrite_);
}

int DatagramReceiver::receive() { return receive(timeoutMs_); }

int DatagramReceiver::receive(unsigned timeoutMs) {
    struct pollfd pfds[2]{};
    pfds[0].fd = sock_;
    pfds[0].events = POLLIN;
    nfds_t nfds = 1;
    if (wakePipeRead_ >= 0) {
        pfds[1].fd = wakePipeRead_;
        pfds[1].events = POLLIN;
        nfds = 2;
    }
    const int waitMs = static_cast<int>(timeoutMs);
    const int rc = ::poll(pfds, nfds, waitMs);
    if (rc <= 0) return -1;

    const uint32_t pollIn = satellite::bits::asUint32(POLLIN);
    const uint32_t sockMask =
        pollIn | satellite::bits::asUint32(POLLERR) | satellite::bits::asUint32(POLLHUP);
    const bool sockReady = satellite::bits::anySet(
        satellite::bits::u32(static_cast<uint16_t>(pfds[0].revents)), sockMask);
    if (nfds == 2 && satellite::bits::anySet(
                         satellite::bits::u32(static_cast<uint16_t>(pfds[1].revents)), pollIn)) {
        char drain[64];
        while (::read(wakePipeRead_, drain, sizeof(drain)) > 0) {}
        if (!sockReady) return -1;
    }
    if (!sockReady) return -1;

    fromLen_ = sizeof(from_);
    return static_cast<int>(recvfrom(sock_, buf_.data(), buf_.size(), MSG_DONTWAIT,
                                     reinterpret_cast<sockaddr*>(&from_), &fromLen_));
}

void DatagramReceiver::wake() {
    if (wakePipeWrite_ < 0) return;
    const char b = 1;
    ssize_t n = 0;
    do { n = ::write(wakePipeWrite_, &b, 1); } while (n < 0 && errno == EINTR);
}

#endif
