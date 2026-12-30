// SPDX-License-Identifier: LGPL-3.0-or-later
// See hermetic.h. A test program talks to this PC only, through ports the system picked. A packet,
// a connection or a name lookup that would leave the PC ends the run and names the test, and so
// does listening on a port a real program may own, Satellite's among them. The program's own calls
// come here: on Windows through its import table, elsewhere because it has these names first.
#include "before_static_objects.h"
#include "hermetic.h"
#include "net/net_compat.h"
#include "test_watch.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <mswsock.h>
#else
#include <dlfcn.h>
#endif

namespace {

// Below the ranges Windows, Linux and macOS pick from.
constexpr uint16_t FIRST_PICKED_PORT = 32768;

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
    if (to->sa_family != AF_INET) return true; // no network
    const uint32_t address = ntohl(reinterpret_cast<const sockaddr_in*>(to)->sin_addr.s_addr);
    if (!isGroup(address)) return isLoopback(address);
    in_addr by{}; // a group is reached through the interface the socket has named
    socklen_t size = sizeof(by);
    return getsockopt(from, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<char*>(&by), &size) ==
               0 &&
           isLoopback(ntohl(by.s_addr));
}

// No address: the socket is connected, and that was judged when it was.
void mayTalk(SOCKET from, const sockaddr* to) {
    if (to == nullptr || staysHere(from, to)) return;
    endRun("a test must not reach " + named(to));
}

void mayListen(const sockaddr* at) {
    if (at->sa_family != AF_INET && at->sa_family != AF_INET6) return;
    // Both families keep the port in the same place.
    const uint16_t port = ntohs(reinterpret_cast<const sockaddr_in*>(at)->sin_port);
    if (port == 0 || port >= FIRST_PICKED_PORT) return;
    endRun("a test must not listen on " + named(at));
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
    return realSendTo(from, data, size, flags, to, toSize);
}

int WSAAPI connectHere(SOCKET from, const sockaddr* to, int toSize) {
    mayTalk(from, to);
    return realConnect(from, to, toSize);
}

int WSAAPI bindPicked(SOCKET socket, const sockaddr* at, int atSize) {
    mayListen(at);
    return realBind(socket, at, atSize);
}

INT WSAAPI lookUpHere(PCSTR name, PCSTR service, const ADDRINFOA* hints, PADDRINFOA* found) {
    mayLookUp(name);
    return realLookUp(name, service, hints, found);
}

INT WSAAPI sendMsgHere(SOCKET from, LPWSAMSG message, DWORD flags, LPDWORD sent,
                       LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    mayTalk(from, message->name);
    return realSendMsg(from, message, flags, sent, overlapped, done);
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
    realBind = replaceImport(L"ws2_32.dll", "bind", &bindPicked);
    realLookUp = replaceImport(L"ws2_32.dll", "getaddrinfo", &lookUpHere);
    realIoctl = replaceImport(L"ws2_32.dll", "WSAIoctl", &ioctlHere);
}
void takeTheNetwork() { satellite::test::orEndRun(&replaceImports); }

} // namespace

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

template <typename Function> void find(Function*& systems, const char* name) {
    systems = reinterpret_cast<Function*>(dlsym(RTLD_NEXT, name));
}

// Not at the first call: some tests count what a thread allocates, and finding them may.
void takeTheNetwork() {
    find(realSendTo, "sendto");
    find(realSendMsg, "sendmsg");
    find(realConnect, "connect");
    find(realBind, "bind");
    find(realLookUp, "getaddrinfo");
#ifdef __linux__
    find(realSendMany, "sendmmsg");
#endif
}

} // namespace

extern "C" {

ssize_t sendto(int fd, const void* buf, size_t n, int flags, const sockaddr* addr,
               socklen_t addr_len) {
    mayTalk(fd, addr);
    return realSendTo(fd, buf, n, flags, addr, addr_len);
}

ssize_t sendmsg(int fd, const msghdr* message, int flags) {
    mayTalk(fd, static_cast<const sockaddr*>(message->msg_name));
    return realSendMsg(fd, message, flags);
}

#ifdef __linux__
int sendmmsg(int fd, mmsghdr* vmessages, unsigned int vlen, int flags) {
    for (unsigned int i = 0; i < vlen; ++i) {
        mayTalk(fd, static_cast<const sockaddr*>(vmessages[i].msg_hdr.msg_name));
    }
    return realSendMany(fd, vmessages, vlen, flags);
}
#endif

int connect(int fd, const sockaddr* addr, socklen_t len) {
    mayTalk(fd, addr);
    return realConnect(fd, addr, len);
}

int bind(int fd, const sockaddr* addr, socklen_t len) {
    mayListen(addr);
    return realBind(fd, addr, len);
}

int getaddrinfo(const char* name, const char* service, const addrinfo* req, addrinfo** pai) {
    mayLookUp(name);
    return realLookUp(name, service, req, pai);
}

} // extern "C"

#endif

SATELLITE_BEFORE_STATIC_OBJECTS(takeTheNetwork)
