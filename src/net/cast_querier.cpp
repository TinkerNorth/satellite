// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cast_querier.h"

#include "core/bits.h"
#include "net/net_compat.h"

#ifdef _WIN32
#include <mswsock.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace satellite::cast {

namespace {

constexpr const char* LOOPBACK = "127.0.0.1";
// Section 17: the longest packet there is, with its headers.
constexpr size_t LONGEST_PACKET = 9000;
// Section 11: every packet goes out with this, so that no router's mistake cuts it short.
constexpr int TIME_TO_LIVE = 255;
constexpr int MOST_ERRORS = 16;

template <typename T> bool setOption(SOCKET socket, int level, int name, const T& value) {
    return ::setsockopt(socket, level, name, reinterpret_cast<const char*>(&value),
                        sizeof(value)) == 0;
}

ip_mreq membership(uint32_t group, uint32_t address) {
    ip_mreq out{};
    out.imr_multiaddr.s_addr = group;
    out.imr_interface.s_addr = address;
    return out;
}

bool contains(const std::vector<uint32_t>& all, uint32_t one) {
    return std::find(all.begin(), all.end(), one) != all.end();
}

SOCKET sharedSocket(uint16_t port) {
    const SOCKET made = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (made == INVALID_SOCKET) return INVALID_SOCKET;
    setOption(made, SOL_SOCKET, SO_REUSEADDR, int{1});
#ifdef SO_REUSEPORT
    setOption(made, SOL_SOCKET, SO_REUSEPORT, int{1});
#endif
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = htons(port);
    // Where a datagram was sent to is told with it, from here on.
    const bool ready = setOption(made, IPPROTO_IP, IP_PKTINFO, int{1}) &&
                       ::bind(made, reinterpret_cast<const sockaddr*>(&any), sizeof(any)) == 0 &&
                       netSetNonBlocking(made, true);
    if (!ready) {
        closesocket(made);
        return INVALID_SOCKET;
    }
    setOption(made, IPPROTO_IP, IP_MULTICAST_TTL, TIME_TO_LIVE);
#ifdef IP_MULTICAST_ALL
    // Linux: hear the group on the interfaces joined here, not on every program's.
    setOption(made, IPPROTO_IP, IP_MULTICAST_ALL, int{0});
#endif
    netDisableUdpConnReset(made);
    return made;
}

struct Datagram {
    bool there = false;
    bool whole = false;
    uint32_t sentTo = 0; // network order
    size_t bytes = 0;
};

#ifdef _WIN32
LPFN_WSARECVMSG receiveMessageOf(SOCKET socket) {
    GUID id = WSAID_WSARECVMSG;
    LPFN_WSARECVMSG out = nullptr;
    DWORD bytes = 0;
    const int failed = WSAIoctl(socket, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id),
                                static_cast<void*>(&out), sizeof(out), &bytes, nullptr, nullptr);
    return failed == 0 ? out : nullptr;
}

Datagram receiveDatagram(SOCKET socket, std::vector<uint8_t>& into, bool& nothingThere) {
    alignas(WSACMSGHDR) std::array<char, 256> control{};
    WSABUF body{static_cast<ULONG>(into.size()), reinterpret_cast<char*>(into.data())};
    sockaddr_in from{};
    WSAMSG message{};
    message.name = reinterpret_cast<sockaddr*>(&from);
    message.namelen = sizeof(from);
    message.lpBuffers = &body;
    message.dwBufferCount = 1;
    message.Control = {static_cast<ULONG>(control.size()), control.data()};
    DWORD bytes = 0;
    const LPFN_WSARECVMSG receive = receiveMessageOf(socket);
    Datagram out;
    if (receive == nullptr || receive(socket, &message, &bytes, nullptr, nullptr) != 0) {
        const int error = WSAGetLastError();
        nothingThere = error == WSAEWOULDBLOCK;
        out.there = error == WSAEMSGSIZE; // and too long to be one of ours
        return out;
    }
    out.there = true;
    out.whole = true;
    out.bytes = bytes;
    for (WSACMSGHDR* part = WSA_CMSG_FIRSTHDR(&message); part != nullptr;
         part = WSA_CMSG_NXTHDR(&message, part)) {
        if (part->cmsg_level != IPPROTO_IP || part->cmsg_type != IP_PKTINFO) continue;
        IN_PKTINFO info{};
        std::memcpy(&info, WSA_CMSG_DATA(part), sizeof(info));
        out.sentTo = info.ipi_addr.s_addr;
    }
    return out;
}
#else
Datagram receiveDatagram(SOCKET socket, std::vector<uint8_t>& into, bool& nothingThere) {
    alignas(cmsghdr) std::array<char, 256> control{};
    iovec body{into.data(), into.size()};
    msghdr message{};
    message.msg_iov = &body;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    const ssize_t bytes = ::recvmsg(socket, &message, 0);
    Datagram out;
    if (bytes < 0) {
        nothingThere = errno == EAGAIN || errno == EWOULDBLOCK;
        return out;
    }
    out.there = true;
    out.whole = !bits::anySet(bits::asUint32(message.msg_flags), bits::asUint32(MSG_TRUNC));
    out.bytes = static_cast<size_t>(bytes);
    for (cmsghdr* part = CMSG_FIRSTHDR(&message); part != nullptr;
         part = CMSG_NXTHDR(&message, part)) {
        if (part->cmsg_level != IPPROTO_IP || part->cmsg_type != IP_PKTINFO) continue;
        in_pktinfo info{};
        std::memcpy(&info, CMSG_DATA(part), sizeof(info));
        out.sentTo = info.ipi_addr.s_addr;
    }
    return out;
}
#endif

} // namespace

std::vector<uint32_t> addressesToAskOn(const std::vector<LocalInterface>& there,
                                       const std::string& chosen, bool loopback) {
    std::vector<uint32_t> all;
    std::vector<uint32_t> chosenOnes;
    for (const LocalInterface& one : there) {
        const uint32_t address = netParseIPv4Nbo(one.ipv4.c_str());
        if (address == 0 || contains(all, address)) continue;
        all.push_back(address);
        if (!chosen.empty() && one.name == chosen) chosenOnes.push_back(address);
    }
    std::vector<uint32_t> out = chosenOnes.empty() ? std::move(all) : std::move(chosenOnes);
    if (loopback) out.push_back(netParseIPv4Nbo(LOOPBACK));
    return out;
}

CastQuerier::CastQuerier(uint16_t port)
    : port_(port), group_(netParseIPv4Nbo(mdns::MULTICAST_GROUP_V4)), buffer_(LONGEST_PACKET) {}

CastQuerier::~CastQuerier() { close(); }

bool CastQuerier::open(const std::vector<uint32_t>& where) {
    close();
    socket_ = sharedSocket(port_);
    if (!isOpen()) return false;
    moveTo(where);
    if (joined_.empty()) close();
    return isOpen();
}

void CastQuerier::close() {
    if (isOpen()) closesocket(socket_);
    socket_ = INVALID_SOCKET;
    joined_.clear();
    errorsInARow_ = 0;
}

bool CastQuerier::moveTo(const std::vector<uint32_t>& where) {
    std::vector<uint32_t> now;
    bool anyNew = false;
    for (const uint32_t address : joined_) {
        if (!contains(where, address)) leave(address);
    }
    for (const uint32_t address : where) {
        const bool known = contains(joined_, address);
        if (!known && !join(address)) continue;
        anyNew = anyNew || !known;
        now.push_back(address);
    }
    joined_ = std::move(now);
    return anyNew;
}

bool CastQuerier::join(uint32_t address) const {
    return setOption(socket_, IPPROTO_IP, IP_ADD_MEMBERSHIP, membership(group_, address));
}

void CastQuerier::leave(uint32_t address) const {
    setOption(socket_, IPPROTO_IP, IP_DROP_MEMBERSHIP, membership(group_, address));
}

bool CastQuerier::ask(const mdns::Packet& question) const {
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_addr.s_addr = group_;
    group.sin_port = htons(port_);
    bool taken = false;
    for (const uint32_t address : joined_) {
        in_addr from{};
        from.s_addr = address;
        if (!setOption(socket_, IPPROTO_IP, IP_MULTICAST_IF, from)) continue;
        // One that is lost is asked again, as any question is.
        const auto sent = ::sendto(socket_, reinterpret_cast<const char*>(question.data()),
                                   static_cast<int>(question.size()), 0,
                                   reinterpret_cast<const sockaddr*>(&group), sizeof(group));
        taken = taken || sent >= 0;
    }
    return taken;
}

std::optional<std::span<const uint8_t>> CastQuerier::hear() {
    if (!isOpen()) return std::nullopt;
    bool nothingThere = false;
    const Datagram datagram = receiveDatagram(socket_, buffer_, nothingThere);
    if (datagram.there) {
        errorsInARow_ = 0;
        const bool ours = datagram.whole && datagram.sentTo == group_;
        return std::span<const uint8_t>(buffer_).first(ours ? datagram.bytes : 0);
    }
    // A socket that only fails would be ready for ever. The next search gets a new one.
    if (!nothingThere && ++errorsInARow_ >= MOST_ERRORS) close();
    return std::nullopt;
}

} // namespace satellite::cast
