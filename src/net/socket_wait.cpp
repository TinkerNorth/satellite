// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/socket_wait.h"

#include "core/bits.h"

#ifndef _WIN32
#include <poll.h>
#endif

#include <algorithm>
#include <cstdint>
#include <limits>
#ifndef _WIN32
#include <vector>
#endif

namespace satellite::net {

namespace {

// Without its bell, which a system out of sockets can deny, it looks up this often.
constexpr int LOOK_UP_MS = 100;
constexpr int FOREVER = -1;

#ifndef _WIN32
using PollEntry = pollfd;
constexpr short TO_READ = POLLIN;
constexpr short TO_WRITE = POLLOUT;

int pollAll(std::vector<PollEntry>& entries, int ms) {
    return ::poll(entries.data(), static_cast<nfds_t>(entries.size()), ms);
}

PollEntry entryFor(SOCKET socket, bool writing) {
    PollEntry entry{};
    entry.fd = socket;
    entry.events = writing ? static_cast<short>(TO_READ + TO_WRITE) : TO_READ;
    return entry;
}
#endif

int msUntil(std::optional<SocketWait::Clock::time_point> until) {
    if (!until) return FOREVER;
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(*until - SocketWait::Clock::now());
    return static_cast<int>(std::clamp<int64_t>(left.count(), 0, std::numeric_limits<int>::max()));
}

SOCKET connectedToItself() {
    const SOCKET bell = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (bell == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in self{};
    self.sin_family = AF_INET;
    self.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(self);
    auto* const address = reinterpret_cast<sockaddr*>(&self);
    if (::bind(bell, address, sizeof(self)) != 0 || ::getsockname(bell, address, &size) != 0 ||
        ::connect(bell, address, sizeof(self)) != 0 || !netSetNonBlocking(bell, true)) {
        closesocket(bell);
        return INVALID_SOCKET;
    }
    netDisableUdpConnReset(bell);
    return bell;
}

} // namespace

SocketWait::SocketWait() {
    if (netInit()) bell_ = connectedToItself();
}

SocketWait::~SocketWait() {
    if (bell_ != INVALID_SOCKET) closesocket(bell_);
    netShutdown();
}

void SocketWait::wake() noexcept {
    if (rung_.exchange(true, std::memory_order_acq_rel)) return; // and not yet heard
    // One that could not be rung is rung by the next.
    if (bell_ != INVALID_SOCKET && ::send(bell_, "", 1, 0) < 0) {
        rung_.store(false, std::memory_order_release);
    }
}

void SocketWait::hush() noexcept {
    char ring = 0;
    while (::recv(bell_, &ring, sizeof(ring), 0) > 0) {}
    // After its datagram is gone, not before: a wake that comes now sends another, which is
    // the next wait's to hear. One that came until now is answered by the end of this one.
    rung_.exchange(false, std::memory_order_acq_rel);
}

void SocketWait::wait(std::span<SocketWatch> sockets, std::optional<Clock::time_point> until) {
#ifdef _WIN32
    // Winsock WSAPoll() never signals POLLOUT or POLLERR when a non-blocking TCP connect()
    // fails (e.g. WSAECONNREFUSED), hanging forever with an infinite timeout. select()
    // reports completed connects in writefds and failed connects in exceptfds.
    fd_set readSet{};
    fd_set writeSet{};
    fd_set exceptSet{};
    FD_ZERO(&readSet);
    FD_ZERO(&writeSet);
    FD_ZERO(&exceptSet);
    for (SocketWatch& watch : sockets) {
        watch.ready = false;
        if (watch.socket == INVALID_SOCKET) continue;
        FD_SET(watch.socket, &readSet);
        if (watch.writing) {
            FD_SET(watch.socket, &writeSet);
            FD_SET(watch.socket, &exceptSet);
        }
    }
    int ms = msUntil(until);
    if (bell_ != INVALID_SOCKET) {
        FD_SET(bell_, &readSet);
    } else {
        rung_.store(false, std::memory_order_release);
        ms = ms == FOREVER ? LOOK_UP_MS : std::min(ms, LOOK_UP_MS);
    }
    if (readSet.fd_count == 0 && writeSet.fd_count == 0 && exceptSet.fd_count == 0) {
        if (ms > 0) Sleep(static_cast<DWORD>(ms));
        return;
    }
    timeval tv{};
    timeval* tvPtr = nullptr;
    if (ms != FOREVER) {
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        tvPtr = &tv;
    }
    const int ready = ::select(0, readSet.fd_count > 0 ? &readSet : nullptr,
                               writeSet.fd_count > 0 ? &writeSet : nullptr,
                               exceptSet.fd_count > 0 ? &exceptSet : nullptr, tvPtr);
    if (ready <= 0) return;
    for (SocketWatch& watch : sockets) {
        if (watch.socket == INVALID_SOCKET) continue;
        watch.ready = FD_ISSET(watch.socket, &readSet) != 0 ||
                      (watch.writing && (FD_ISSET(watch.socket, &writeSet) != 0 ||
                                         FD_ISSET(watch.socket, &exceptSet) != 0));
    }
    if (bell_ != INVALID_SOCKET && FD_ISSET(bell_, &readSet) != 0) hush();
#else
    std::vector<PollEntry> entries;
    entries.reserve(sockets.size() + 1);
    for (SocketWatch& watch : sockets) {
        watch.ready = false;
        entries.push_back(entryFor(watch.socket, watch.writing));
    }
    int ms = msUntil(until);
    if (bell_ != INVALID_SOCKET) {
        entries.push_back(entryFor(bell_, false));
    } else {
        rung_.store(false, std::memory_order_release);
        ms = ms == FOREVER ? LOOK_UP_MS : std::min(ms, LOOK_UP_MS);
    }
    if (pollAll(entries, ms) <= 0) return;
    for (size_t i = 0; i < sockets.size(); i++) sockets[i].ready = entries[i].revents != 0;
    if (bell_ != INVALID_SOCKET && entries.back().revents != 0) hush();
#endif
}

} // namespace satellite::net
