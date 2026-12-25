// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/socket_wait.h"

#include "core/bits.h"

#ifndef _WIN32
#include <poll.h>
#endif

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace satellite::net {

namespace {

#ifdef _WIN32
using PollEntry = WSAPOLLFD;
constexpr SHORT TO_READ = POLLRDNORM;
constexpr SHORT TO_WRITE = POLLWRNORM;
int pollAll(std::vector<PollEntry>& entries, int ms) {
    return WSAPoll(entries.data(), static_cast<ULONG>(entries.size()), ms);
}
#else
using PollEntry = pollfd;
constexpr short TO_READ = POLLIN;
constexpr short TO_WRITE = POLLOUT;
int pollAll(std::vector<PollEntry>& entries, int ms) {
    return ::poll(entries.data(), static_cast<nfds_t>(entries.size()), ms);
}
#endif

// Without its bell, which a system out of sockets can deny, it looks up this often.
constexpr int LOOK_UP_MS = 100;
constexpr int FOREVER = -1;

PollEntry entryFor(SOCKET socket, bool writing) {
    PollEntry entry{};
    entry.fd = socket;
    entry.events = writing ? static_cast<short>(TO_READ + TO_WRITE) : TO_READ;
    return entry;
}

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
}

} // namespace satellite::net
