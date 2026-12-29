// SPDX-License-Identifier: LGPL-3.0-or-later

// Winsock/BSD-sockets compatibility shim (header-only) for src/net/.
// On Windows this header MUST be included before <windows.h> so <winsock2.h> is
// seen first; otherwise <windows.h> auto-pulls winsock1.
#pragma once

#include "core/bits.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <cerrno>
#endif

#include <chrono>
#include <cstddef>
#include <thread>

#ifndef _WIN32
using SOCKET = int;
#ifndef INVALID_SOCKET
constexpr int INVALID_SOCKET = -1;
#endif
#ifndef SOCKET_ERROR
constexpr int SOCKET_ERROR = -1;
#endif

inline int closesocket(SOCKET s) { return ::close(s); }
#endif

// WSAStartup/WSACleanup on Windows; no-op elsewhere.
inline bool netInit() {
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return true;
#endif
}

inline void netShutdown() {
#ifdef _WIN32
    WSACleanup();
#endif
}

inline bool netSetNonBlocking(SOCKET s, bool nonblock) {
#ifdef _WIN32
    u_long v = nonblock ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &v) == 0;
#else
    int flags = ::fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    const uint32_t bitsNow = satellite::bits::asUint32(flags);
    const uint32_t nonBlockBit = satellite::bits::asUint32(O_NONBLOCK);
    flags = satellite::bits::asInt32(nonblock ? (bitsNow | nonBlockBit) : (bitsNow & ~nonBlockBit));
    return ::fcntl(s, F_SETFL, flags) == 0;
#endif
}

inline void netSetRecvTimeoutMs(SOCKET s, unsigned ms) {
#ifdef _WIN32
    DWORD t = ms;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
#else
    timeval tv;
    tv.tv_sec = static_cast<time_t>(ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((ms % 1000) * 1000);
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

// Before the bind. Windows otherwise lets a wildcard bind stand beside another
// program's bind of the same port on one address, and that program gets the
// datagrams; and lets a later program do the same to this one. POSIX refuses both
// as it is, unless a socket asks for reuse.
#ifdef _WIN32
inline bool netClaimPortAlone(SOCKET s) {
    const BOOL alone = TRUE;
    return ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&alone),
                        sizeof(alone)) == 0;
}
#else
inline bool netClaimPortAlone(SOCKET /*s*/) { return true; }
#endif

// Takes a UDP port for a moment, as the listeners take theirs. The system's error; 0: none.
inline int netTryUdpPort(uint16_t port) {
    const SOCKET probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = INADDR_ANY;
    const bool taken =
        probe != INVALID_SOCKET && netClaimPortAlone(probe) &&
        ::bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != SOCKET_ERROR;
#ifdef _WIN32
    const int error = taken ? 0 : WSAGetLastError();
#else
    const int error = taken ? 0 : errno;
#endif
    if (probe != INVALID_SOCKET) closesocket(probe);
    return error;
}

// Whether somebody holds a UDP port. Any other error says nothing about the port.
inline bool netUdpPortIsHeld(uint16_t port) {
    const int error = netTryUdpPort(port);
#ifdef _WIN32
    // The second is Winsock's answer for one held with exclusive use, or set aside by Windows.
    return error == WSAEADDRINUSE || error == WSAEACCES;
#else
    return error == EADDRINUSE;
#endif
}

// Suppress Winsock's "connection reset" errors on UDP recvfrom following an
// ICMP Port Unreachable reply from a downed peer. No-op on POSIX, where
// recvfrom() is not affected by that quirk.
#ifdef _WIN32
inline void netDisableUdpConnReset(SOCKET s) {
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
    BOOL bNewBehavior = FALSE;
    DWORD dwBytesReturned = 0;
    ::WSAIoctl(s, SIO_UDP_CONNRESET, &bNewBehavior, sizeof(bNewBehavior), nullptr, 0,
               &dwBytesReturned, nullptr, nullptr);
}
#else
inline void netDisableUdpConnReset(SOCKET /*s*/) {}
#endif

inline void netSleepMs(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Fill `buf` with this host's short name. Returns true on success.
inline bool netGetHostname(char* buf, std::size_t len) {
#ifdef _WIN32
    auto sz = static_cast<DWORD>(len);
    return ::GetComputerNameA(buf, &sz) != 0;
#else
    return ::gethostname(buf, len) == 0;
#endif
}

// Parse dotted-quad IPv4 into network-byte-order uint32 via ::inet_pton; 0 on invalid input.
inline uint32_t netParseIPv4Nbo(const char* text) noexcept {
    if (text == nullptr || text[0] == '\0') return 0U;
    in_addr addr{};
    return ::inet_pton(AF_INET, text, &addr) == 1 ? static_cast<uint32_t>(addr.s_addr) : 0U;
}
