// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/receive_wake.h"

#include <chrono>
#include <mutex>

namespace {

constexpr int WAKE_ATTEMPTS = 100;
constexpr auto WAKE_RETRY = std::chrono::milliseconds(10);

} // namespace

void ReceiveWake::arm(SOCKET sock, uint16_t port) {
    const std::lock_guard<TrackedMutex> lk(mtx_);
    while (left_.try_acquire()) {} // of the socket before
    sock_ = sock;
    port_ = port;
}

void ReceiveWake::disarm() {
    leave();
    const std::lock_guard<TrackedMutex> lk(mtx_);
    sock_ = INVALID_SOCKET;
}

void ReceiveWake::wake() {
    const std::lock_guard<TrackedMutex> lk(mtx_);
    if (sock_ == INVALID_SOCKET) return;
    sockaddr_in self{};
    self.sin_family = AF_INET;
    self.sin_port = htons(port_);
    self.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(sock_, "", 0, 0, reinterpret_cast<const sockaddr*>(&self), sizeof(self));
    for (int attempt = 0; attempt < WAKE_ATTEMPTS; ++attempt) {
        if (left_.try_acquire_for(WAKE_RETRY)) {
            sock_ = INVALID_SOCKET;
            return;
        }
#ifdef _WIN32
        sendto(sock_, "", 0, 0, reinterpret_cast<const sockaddr*>(&self), sizeof(self));
        CancelIoEx(reinterpret_cast<HANDLE>(sock_), nullptr);
#else
        sendto(sock_, "", 0, 0, reinterpret_cast<const sockaddr*>(&self), sizeof(self));
        if (attempt == 5) ::shutdown(sock_, SHUT_RDWR);
#endif
    }
}
