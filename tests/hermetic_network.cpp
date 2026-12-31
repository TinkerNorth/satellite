// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. A test program talks to this PC only, and hears this PC only, through ports the
// system picked for it. A packet, a connection or a name lookup that would leave the PC ends the
// run and names the test, and so does listening on another address or on any other port, and
// talking to the Satellite that is installed here. The program's own calls come here: on Windows
// through its import table, elsewhere because it has these names first.
#include "before_static_objects.h"
#include "core/types.h"
#include "gamestream/gs_types.h"
#include "hermetic.h"
#include "net/net_compat.h"
#include "test_watch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <mswsock.h>
#else
#include <net/if.h>
#include <sys/un.h>
#endif

namespace {

namespace gs = satellite::gamestream;

// The ports the system has picked for this program. A real program may own any other.
std::array<std::atomic<bool>, 65536> picked{};

std::string named(const sockaddr* at) {
    std::array<char, INET6_ADDRSTRLEN> text{};
    uint16_t port = 0;
    if (at->sa_family == AF_INET) {
        const auto* const v4 = reinterpret_cast<const sockaddr_in*>(at);
        inet_ntop(AF_INET, &v4->sin_addr, text.data(), text.size());
        port = ntohs(v4->sin_port);
    } else {
        const auto* const v6 = reinterpret_cast<const sockaddr_in6*>(at);
        inet_ntop(AF_INET6, &v6->sin6_addr, text.data(), text.size());
        port = ntohs(v6->sin6_port);
    }
    return std::string(text.data()) + " port " + std::to_string(port);
}

[[noreturn]] void endRun(const std::string& why) { satellite::test::endRun(why.c_str()); }

bool isLoopback(uint32_t address) { return address >> 24U == 127U; }
bool isGroup(uint32_t address) { return address >> 28U == 0xEU; }

bool staysHere(SOCKET from, const sockaddr* to) {
    if (to->sa_family == AF_INET6) {
        const in6_addr& address = reinterpret_cast<const sockaddr_in6*>(to)->sin6_addr;
        return IN6_IS_ADDR_LOOPBACK(&address) != 0;
    }
    const uint32_t address = ntohl(reinterpret_cast<const sockaddr_in*>(to)->sin_addr.s_addr);
    if (!isGroup(address)) return isLoopback(address);
    in_addr by{}; // a group is reached through the interface the socket has named
    socklen_t size = sizeof(by);
    return getsockopt(from, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<char*>(&by), &size) ==
               0 &&
           isLoopback(ntohl(by.s_addr));
}

bool isNetwork(const sockaddr* at) { return at->sa_family == AF_INET || at->sa_family == AF_INET6; }

// Both families keep it in the same place.
uint16_t portOf(const sockaddr* at) {
    return ntohs(reinterpret_cast<const sockaddr_in*>(at)->sin_port);
}

// Where a Satellite listens, unless its owner has said otherwise.
constexpr std::array SATELLITES = {
    DEFAULT_UDP_PORT,
    DEFAULT_WEB_PORT,
    DEFAULT_DISC_PORT,
    DEFAULT_SCREEN_PORT,
    DEFAULT_CLIENT_PORT,
#ifndef __linux__ // which picks ports from among these, so that a test's own peer may have one
    int{gs::DEFAULT_HTTP_PORT},
    int{gs::DEFAULT_HTTPS_PORT},
    int{gs::DEFAULT_RTSP_PORT},
    int{gs::DEFAULT_VIDEO_PORT},
    int{gs::DEFAULT_CONTROL_PORT},
    int{gs::DEFAULT_AUDIO_PORT},
#endif
};

bool isASatellites(uint16_t port) {
    return !picked[port] && std::ranges::find(SATELLITES, port) != SATELLITES.end();
}

#ifdef _WIN32
void mayReach(const sockaddr* /*to*/) {} // Satellite for Windows has no such socket
#else
// A socket in a folder is another program's door: a compositor's, a bus's, a sound server's.
void mayReach(const sockaddr* to) {
    if (to->sa_family != AF_UNIX) return;
    const auto* const door = reinterpret_cast<const sockaddr_un*>(to);
    const std::string path(door->sun_path, strnlen(door->sun_path, sizeof(door->sun_path)));
    if (path.starts_with(satellite::test::ownFolder().native())) return;
    endRun("a test must not reach " + (path.empty() ? "a socket with no path" : path));
}
#endif

// No address: the socket is connected, and that was judged when it was.
void mayTalk(SOCKET from, const sockaddr* to) {
    if (to == nullptr) return;
    if (!isNetwork(to)) return mayReach(to);
    if (staysHere(from, to) && !isASatellites(portOf(to))) return;
    endRun("a test must not reach " + named(to));
}

bool isEveryAddress(const sockaddr* at) {
    if (at->sa_family == AF_INET) {
        return reinterpret_cast<const sockaddr_in*>(at)->sin_addr.s_addr == htonl(INADDR_ANY);
    }
    return IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<const sockaddr_in6*>(at)->sin6_addr) != 0;
}

void mayListen(SOCKET socket, const sockaddr* at) {
    const bool isPicked = portOf(at) == 0 || picked[portOf(at)];
    if (isPicked && (isEveryAddress(at) || staysHere(socket, at))) return;
    endRun("a test must not listen on " + named(at));
}

std::atomic<int> nextSendError{0};

// Whether this call is the one that is to fail, which has the error then.
bool isRefused() {
    const int error = nextSendError.exchange(0);
    if (error == 0) return false;
#ifdef _WIN32
    WSASetLastError(error);
#else
    errno = error;
#endif
    return true;
}

void mayLookUp(const char* name) {
    in6_addr literal{};
    if (name == nullptr || std::strcmp(name, "localhost") == 0 ||
        inet_pton(AF_INET, name, &literal) == 1 || inet_pton(AF_INET6, name, &literal) == 1) {
        return;
    }
    endRun(std::string("a test must not look up ") + name);
}

} // namespace

void satellite::test::refuseNextSend(int error) noexcept { nextSendError = error; }

#ifdef _WIN32

namespace {

decltype(&::sendto) realSendTo = nullptr;
decltype(&::connect) realConnect = nullptr;
decltype(&::bind) realBind = nullptr;
decltype(&::getaddrinfo) realLookUp = nullptr;
decltype(&::WSAIoctl) realIoctl = nullptr;
LPFN_WSASENDMSG realSendMsg = nullptr;

int WSAAPI sendToHere(SOCKET from, const char* data, int size, int flags, const sockaddr* to,
                      int toSize) {
    mayTalk(from, to);
    return isRefused() ? SOCKET_ERROR : realSendTo(from, data, size, flags, to, toSize);
}

int WSAAPI connectHere(SOCKET from, const sockaddr* to, int toSize) {
    mayTalk(from, to);
    return realConnect(from, to, toSize);
}

std::array<std::atomic<bool>, 65536> alone{}; // by port

// Windows asks the person about a program that other machines can reach, and keeps the answer as a
// firewall rule. So every address of the PC becomes the one that is its own.
int WSAAPI bindHere(SOCKET socket, const sockaddr* at, int atSize) {
    if (!isNetwork(at)) return realBind(socket, at, atSize);
    mayListen(socket, at);
    BOOL asked = FALSE;
    int size = sizeof(asked);
    getsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<char*>(&asked), &size);

    sockaddr_storage here{};
    std::memcpy(&here, at, std::min(static_cast<size_t>(atSize), sizeof(here)));
    if (isEveryAddress(at) && at->sa_family == AF_INET) {
        reinterpret_cast<sockaddr_in&>(here).sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (isEveryAddress(at)) {
        reinterpret_cast<sockaddr_in6&>(here).sin6_addr = in6addr_loopback;
    }
    auto* const address = reinterpret_cast<sockaddr*>(&here);
    const int failed = realBind(socket, address, atSize);
    const int error = WSAGetLastError();
    getsockname(socket, address, &atSize); // on a failure, still the port that was asked for
    alone[portOf(address)] = asked != FALSE;
    if (failed == 0) picked[portOf(address)] = true;
    WSASetLastError(error);
    return failed;
}

INT WSAAPI lookUpHere(PCSTR name, PCSTR service, const ADDRINFOA* hints, PADDRINFOA* found) {
    mayLookUp(name);
    return realLookUp(name, service, hints, found);
}

INT WSAAPI sendMsgHere(SOCKET from, LPWSAMSG message, DWORD flags, LPDWORD sent,
                       LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    mayTalk(from, message->name);
    return isRefused() ? SOCKET_ERROR : realSendMsg(from, message, flags, sent, overlapped, done);
}

// WSASendMsg is no import: a program asks the socket for it.
int WSAAPI ioctlHere(SOCKET socket, DWORD code, LPVOID in, DWORD inSize, LPVOID out, DWORD outSize,
                     LPDWORD returned, LPWSAOVERLAPPED overlapped,
                     LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    const int failed =
        realIoctl(socket, code, in, inSize, out, outSize, returned, overlapped, done);
    const GUID sendMsg = WSAID_WSASENDMSG;
    if (failed == 0 && code == SIO_GET_EXTENSION_FUNCTION_POINTER && inSize == sizeof(sendMsg) &&
        std::memcmp(in, &sendMsg, sizeof(sendMsg)) == 0) {
        auto& given = *static_cast<LPFN_WSASENDMSG*>(out);
        realSendMsg = given;
        given = &sendMsgHere;
    }
    return failed;
}

void replaceImports() {
    using satellite::test::replaceImport;
    realSendTo = replaceImport(L"ws2_32.dll", "sendto", &sendToHere);
    realConnect = replaceImport(L"ws2_32.dll", "connect", &connectHere);
    realBind = replaceImport(L"ws2_32.dll", "bind", &bindHere);
    realLookUp = replaceImport(L"ws2_32.dll", "getaddrinfo", &lookUpHere);
    realIoctl = replaceImport(L"ws2_32.dll", "WSAIoctl", &ioctlHere);
}
void takeTheNetwork() { satellite::test::orEndRun(&replaceImports); }

} // namespace

bool satellite::test::askedAlone(uint16_t port) noexcept { return alone[port]; }

#else

namespace {

decltype(&::sendto) realSendTo = nullptr;
decltype(&::sendmsg) realSendMsg = nullptr;
decltype(&::connect) realConnect = nullptr;
decltype(&::bind) realBind = nullptr;
decltype(&::getaddrinfo) realLookUp = nullptr;
#ifdef __linux__
decltype(&::sendmmsg) realSendMany = nullptr;
#endif

// Whatever address the socket is bound to then, nothing from another machine reaches it, and
// nothing it sends reaches one.
#ifdef __linux__
bool keepHere(int fd, int /*family*/) {
    return setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) == 0;
}
#else
bool keepHere(int fd, int family) {
    const unsigned int here = if_nametoindex("lo0");
    return family == AF_INET6
               ? setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &here, sizeof(here)) == 0
               : setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &here, sizeof(here)) == 0;
}
#endif

// Not at the first call: some tests count what a thread allocates, and finding them may.
void takeTheNetwork() {
    using satellite::test::systems;
    realSendTo = systems(&::sendto, "sendto");
    realSendMsg = systems(&::sendmsg, "sendmsg");
    realConnect = systems(&::connect, "connect");
    realBind = systems(&::bind, "bind");
    realLookUp = systems(&::getaddrinfo, "getaddrinfo");
#ifdef __linux__
    realSendMany = systems(&::sendmmsg, "sendmmsg");
#endif
}

} // namespace

extern "C" {

ssize_t sendto(int fd, const void* buf, size_t n, int flags, const sockaddr* addr,
               socklen_t addr_len) {
    mayTalk(fd, addr);
    return isRefused() ? SOCKET_ERROR : realSendTo(fd, buf, n, flags, addr, addr_len);
}

ssize_t sendmsg(int fd, const msghdr* message, int flags) {
    mayTalk(fd, static_cast<const sockaddr*>(message->msg_name));
    return isRefused() ? SOCKET_ERROR : realSendMsg(fd, message, flags);
}

#ifdef __linux__
int sendmmsg(int fd, mmsghdr* vmessages, unsigned int vlen, int flags) {
    for (unsigned int i = 0; i < vlen; ++i) {
        mayTalk(fd, static_cast<const sockaddr*>(vmessages[i].msg_hdr.msg_name));
    }
    return isRefused() ? SOCKET_ERROR : realSendMany(fd, vmessages, vlen, flags);
}
#endif

int connect(int fd, const sockaddr* addr, socklen_t len) {
    mayTalk(fd, addr);
    return realConnect(fd, addr, len);
}

int bind(int fd, const sockaddr* addr, socklen_t len) {
    if (isNetwork(addr)) {
        mayListen(fd, addr);
        if (!keepHere(fd, addr->sa_family)) endRun("a socket of this test cannot be kept here");
    }
    const int failed = realBind(fd, addr, len);
    sockaddr_storage at{};
    socklen_t size = sizeof(at);
    auto* const address = reinterpret_cast<sockaddr*>(&at);
    if (failed == 0 && isNetwork(addr) && getsockname(fd, address, &size) == 0) {
        picked[portOf(address)] = true;
    }
    return failed;
}

int getaddrinfo(const char* name, const char* service, const addrinfo* req, addrinfo** pai) {
    mayLookUp(name);
    return realLookUp(name, service, req, pai);
}

} // extern "C"

#endif

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheNetwork)
