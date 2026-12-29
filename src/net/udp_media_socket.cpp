// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/udp_media_socket.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <thread>

#ifdef _WIN32
#include "net/udp_send_batch.h"

#include <qos2.h>

#include <cstring>
#include <vector>
#else
#ifdef __linux__
#include "net/udp_send_batch.h"

#include <netinet/udp.h>
#include <cstring>
#endif
#include <poll.h>
#endif

namespace satellite::screen {

namespace {

#ifndef _WIN32
// DSCP AF41 (34) << 2: Wi-Fi maps it to its video class. On Windows IP_TOS is
// ignored by the OS; per-destination marking goes through qWAVE instead.
constexpr int TOS_VIDEO = 0x88;
#endif
// LIVE-SAT-7: 2 MiB initial SO_SNDBUF prevents 4K IDR burst datagramsNotSent drops.
constexpr size_t FIRST_SEND_BUFFER_BYTES = size_t{2} * 1024 * 1024;
constexpr int RECEIVE_BUFFER_BYTES = 1024 * 1024;

constexpr uint32_t ERRORS_BEFORE_BACK_OFF = 16;
constexpr auto ERROR_BACK_OFF = std::chrono::milliseconds(10);
// A system whose network card is behind says so and calls the socket writable all the
// same, so there is nothing to wait on.
constexpr auto OUT_OF_BUFFERS_WAIT = std::chrono::microseconds(500);

#ifdef _WIN32
#ifndef UDP_SEND_MSG_SIZE
// IPPROTO_UDP option from Windows 10 2004+ ws2ipdef.h (absent in older MinGW headers).
constexpr int UDP_SEND_MSG_SIZE = 2;
#endif
constexpr size_t MAX_USO_SEGMENTS = 32;
// Stay below the 64 KiB Windows USO send ceiling while covering typical frame bursts.
constexpr size_t MAX_USO_TOTAL_BYTES = 60000;

template <typename Fn> Fn procAddress(HMODULE module, const char* name) noexcept {
    using Anything = void (*)();
    return reinterpret_cast<Fn>(reinterpret_cast<Anything>(GetProcAddress(module, name)));
}
#endif

#ifdef __linux__
#ifndef UDP_SEGMENT
constexpr int UDP_SEGMENT = 103;
#endif
constexpr size_t MAX_GSO_SEGMENTS = 32;
constexpr size_t MAX_GSO_TOTAL_BYTES = 60000;
#endif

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

#ifdef _WIN32

struct UdpMediaSocket::QwaveState {
    using CreateHandleFn = BOOL(WINAPI*)(PQOS_VERSION, PHANDLE);
    using CloseHandleFn = BOOL(WINAPI*)(HANDLE);
    using AddSocketToFlowFn = BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, QOS_TRAFFIC_TYPE, DWORD,
                                            PQOS_FLOWID);
    using RemoveSocketFromFlowFn = BOOL(WINAPI*)(HANDLE, SOCKET, QOS_FLOWID, DWORD);

    struct Flow {
        MediaAddress address;
        QOS_FLOWID id = 0;
    };

    HMODULE module = nullptr;
    CreateHandleFn createHandle = nullptr;
    CloseHandleFn closeHandle = nullptr;
    AddSocketToFlowFn addSocketToFlow = nullptr;
    RemoveSocketFromFlowFn removeSocketFromFlow = nullptr;

    HANDLE handle = nullptr;
    std::vector<Flow> flows;
    std::vector<MediaAddress> unmarkable;
    bool unavailable = false;
    bool unavailableLogged = false;
    bool flowErrorLogged = false;

    ~QwaveState() {
        if (handle != nullptr && closeHandle != nullptr) closeHandle(handle);
        if (module != nullptr) FreeLibrary(module);
    }

    bool ensureLoaded(DWORD& outError) {
        if (module != nullptr) return createHandle != nullptr;
        wchar_t sysDir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            outError = GetLastError();
            return false;
        }
        const std::wstring dllPath = std::wstring(sysDir, len) + L"\\qwave.dll";
        module = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module == nullptr) {
            outError = GetLastError();
            return false;
        }
        createHandle = procAddress<CreateHandleFn>(module, "QOSCreateHandle");
        closeHandle = procAddress<CloseHandleFn>(module, "QOSCloseHandle");
        addSocketToFlow = procAddress<AddSocketToFlowFn>(module, "QOSAddSocketToFlow");
        removeSocketFromFlow =
            procAddress<RemoveSocketFromFlowFn>(module, "QOSRemoveSocketFromFlow");
        if (createHandle == nullptr || closeHandle == nullptr || addSocketToFlow == nullptr ||
            removeSocketFromFlow == nullptr) {
            outError = ERROR_PROC_NOT_FOUND;
            FreeLibrary(module);
            module = nullptr;
            createHandle = nullptr;
            closeHandle = nullptr;
            addSocketToFlow = nullptr;
            removeSocketFromFlow = nullptr;
            return false;
        }
        return true;
    }
};

void UdpMediaSocket::noteOnce(bool& logged, LogLevel level, const std::string& message) {
    if (logged || log_ == nullptr) return;
    logged = true;
    log_->logMsg(level, "screen", message);
}

void UdpMediaSocket::probeUso() noexcept {
    usoEnabled_ = false;
    wsaSendMsg_ = nullptr;
    GUID guid = WSAID_WSASENDMSG;
    DWORD bytes = 0;
    const int extRc =
        WSAIoctl(socket_, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid),
                 static_cast<void*>(&wsaSendMsg_), sizeof(wsaSendMsg_), &bytes, nullptr, nullptr);
    if (extRc != 0 || wsaSendMsg_ == nullptr) {
        wsaSendMsg_ = nullptr;
        return;
    }
    DWORD currentSize = 0;
    int optLen = static_cast<int>(sizeof(currentSize));
    if (getsockopt(socket_, IPPROTO_UDP, UDP_SEND_MSG_SIZE, reinterpret_cast<char*>(&currentSize),
                   &optLen) == 0) {
        usoEnabled_ = true;
    }
}

UdpMediaSocket::UsoResult UdpMediaSocket::sendBatchUso(std::span<const OutgoingDatagram> batchRun,
                                                       const UdpSendRun& batch) noexcept {
    std::array<WSABUF, MAX_USO_SEGMENTS> buffers{};
    for (size_t i = 0; i < batch.count; ++i) {
        buffers[i].buf = const_cast<CHAR*>(reinterpret_cast<const CHAR*>(batchRun[i].bytes.data()));
        buffers[i].len = static_cast<ULONG>(batchRun[i].bytes.size());
    }

    sockaddr_in to = socketAddress(batchRun[0].to);
    alignas(WSACMSGHDR) std::array<char, WSA_CMSG_SPACE(sizeof(DWORD))> control{};

    WSAMSG msg{};
    msg.name = reinterpret_cast<LPSOCKADDR>(&to);
    msg.namelen = static_cast<INT>(sizeof(to));
    msg.lpBuffers = buffers.data();
    msg.dwBufferCount = static_cast<DWORD>(batch.count);
    msg.Control.buf = control.data();
    msg.Control.len = static_cast<ULONG>(control.size());

    LPWSACMSGHDR cmsg = WSA_CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr) {
        usoEnabled_ = false;
        return UsoResult::Unsupported;
    }
    cmsg->cmsg_level = IPPROTO_UDP;
    cmsg->cmsg_type = UDP_SEND_MSG_SIZE;
    cmsg->cmsg_len = WSA_CMSG_LEN(sizeof(DWORD));
    const auto segSize = static_cast<DWORD>(batch.segmentSize);
    std::memcpy(WSA_CMSG_DATA(cmsg), &segSize, sizeof(segSize));

    DWORD bytesSent = 0;
    if (wsaSendMsg_(socket_, &msg, 0, &bytesSent, nullptr, nullptr) == 0) {
        return UsoResult::Sent;
    }

    const int error = lastSocketError();
    if (error == WSAEWOULDBLOCK || error == WSAENOBUFS) {
        outOfBuffers_ = (error == WSAENOBUFS);
        return UsoResult::Full;
    }
    // NIC/VPN/OS rejected coalesced send; fall back permanently to plain sends on this socket.
    usoEnabled_ = false;
    return UsoResult::Unsupported;
}

void UdpMediaSocket::clearQwaveFlows() noexcept {
    if (!qwave_) return;
    if (qwave_->handle != nullptr && qwave_->removeSocketFromFlow != nullptr &&
        socket_ != INVALID_SOCKET) {
        for (const QwaveState::Flow& flow : qwave_->flows) {
            qwave_->removeSocketFromFlow(qwave_->handle, socket_, flow.id, 0);
        }
    }
    qwave_->flows.clear();
    qwave_->unmarkable.clear();
    if (qwave_->handle != nullptr && qwave_->closeHandle != nullptr) {
        qwave_->closeHandle(qwave_->handle);
        qwave_->handle = nullptr;
    }
}

#endif

#ifdef _WIN32
UdpMediaSocket::UdpMediaSocket(ILogPort* log) noexcept : log_(log) {}
#else
UdpMediaSocket::UdpMediaSocket(ILogPort* /*log*/) noexcept {}
#endif

UdpMediaSocket::~UdpMediaSocket() { UdpMediaSocket::close(); }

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
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE) && defined(NET_SERVICE_TYPE_VI)
    // Mark interactive video class on macOS so Wi-Fi WMM maps directly to AC_VI.
    setOption(socket_, SOL_SOCKET, SO_NET_SERVICE_TYPE, NET_SERVICE_TYPE_VI);
#endif
#ifdef __linux__
    gsoEnabled_ = true;
#endif
    setOption(socket_, SOL_SOCKET, SO_RCVBUF, RECEIVE_BUFFER_BYTES);
    setSendBuffer(FIRST_SEND_BUFFER_BYTES);
#ifdef _WIN32
    // There is no flag for one call. receive() waits for a datagram by itself.
    if (!netSetNonBlocking(socket_, true)) return failed("non-blocking");
    probeUso();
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
#ifdef _WIN32
    clearQwaveFlows();
    usoEnabled_ = false;
    wsaSendMsg_ = nullptr;
#endif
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

#ifdef __linux__
UdpMediaSocket::GsoResult UdpMediaSocket::sendBatchGso(std::span<const OutgoingDatagram> batchRun,
                                                       const UdpSendRun& batch) noexcept {
    std::array<iovec, MAX_GSO_SEGMENTS> iovs{};
    for (size_t i = 0; i < batch.count; ++i) {
        iovs[i].iov_base = const_cast<uint8_t*>(batchRun[i].bytes.data());
        iovs[i].iov_len = batchRun[i].bytes.size();
    }

    sockaddr_in to = socketAddress(batchRun[0].to);
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(uint16_t))> control{};

    msghdr msg{};
    msg.msg_name = &to;
    msg.msg_namelen = sizeof(to);
    msg.msg_iov = iovs.data();
    msg.msg_iovlen = batch.count;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();

    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr) {
        gsoEnabled_ = false;
        return GsoResult::Unsupported;
    }
    cmsg->cmsg_level = SOL_UDP;
    cmsg->cmsg_type = UDP_SEGMENT;
    cmsg->cmsg_len = CMSG_LEN(sizeof(uint16_t));
    const auto segSize = static_cast<uint16_t>(batch.segmentSize);
    std::memcpy(CMSG_DATA(cmsg), &segSize, sizeof(segSize));

    for (;;) {
        const ssize_t sent = sendmsg(socket_, &msg, MSG_DONTWAIT);
        if (sent >= 0) return GsoResult::Sent;
        const int error = errno;
        if (error == EINTR) continue;
        if (error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS) {
            outOfBuffers_ = (error == ENOBUFS);
            return GsoResult::Full;
        }
        // NIC, tunnel, or older kernel rejected UDP_SEGMENT; fall back permanently to sendmmsg.
        gsoEnabled_ = false;
        return GsoResult::Unsupported;
    }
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
        if (gsoEnabled_) {
            const UdpSendRun batch =
                planUdpSendRun(run, offset, MAX_GSO_SEGMENTS, MAX_GSO_TOTAL_BYTES);
            if (batch.count >= 2) {
                const GsoResult gso = sendBatchGso(run.subspan(offset, batch.count), batch);
                if (gso == GsoResult::Sent) {
                    out.taken += batch.count;
                    offset += batch.count;
                    continue;
                }
                if (gso == GsoResult::Full) {
                    out.full = true;
                    break;
                }
            }
        }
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
    size_t index = 0;
    while (index < run.size()) {
#ifdef _WIN32
        if (usoEnabled_) {
            const UdpSendRun batch =
                planUdpSendRun(run, index, MAX_USO_SEGMENTS, MAX_USO_TOTAL_BYTES);
            if (batch.count >= 2) {
                const UsoResult uso = sendBatchUso(run.subspan(index, batch.count), batch);
                if (uso == UsoResult::Sent) {
                    out.taken += batch.count;
                    index += batch.count;
                    continue;
                }
                if (uso == UsoResult::Full) {
                    out.full = true;
                    break;
                }
            }
        }
#endif
        const SendOne one = sendOne(run[index]);
        if (one == SendOne::Full) {
            out.full = true;
            break;
        }
        if (one == SendOne::Failed) out.failed++;
        out.taken++;
        index++;
    }
#endif
    return out;
}

#ifdef _WIN32
void UdpMediaSocket::setDestinations(std::span<const MediaAddress> to) {
    if (socket_ == INVALID_SOCKET) return;
    if (to.empty()) {
        if (qwave_) {
            if (qwave_->handle != nullptr && qwave_->removeSocketFromFlow != nullptr) {
                for (const QwaveState::Flow& flow : qwave_->flows) {
                    qwave_->removeSocketFromFlow(qwave_->handle, socket_, flow.id, 0);
                }
            }
            qwave_->flows.clear();
            qwave_->unmarkable.clear();
        }
        return;
    }

    if (!qwave_) qwave_ = std::make_unique<QwaveState>();
    if (qwave_->unavailable) return;

    if (qwave_->handle == nullptr) {
        DWORD err = 0;
        if (!qwave_->ensureLoaded(err)) {
            qwave_->unavailable = true;
            noteOnce(qwave_->unavailableLogged, LogLevel::INFO,
                     "qWave (qwave.dll) unavailable (error " + std::to_string(err) +
                         "); media datagrams will be sent unmarked");
            return;
        }
        QOS_VERSION version{1, 0};
        if (qwave_->createHandle(&version, &qwave_->handle) == 0 || qwave_->handle == nullptr) {
            const DWORD createErr = GetLastError();
            qwave_->handle = nullptr;
            qwave_->unavailable = true;
            noteOnce(qwave_->unavailableLogged, LogLevel::INFO,
                     "qWave QoS service unavailable (error " + std::to_string(createErr) +
                         "); media datagrams will be sent unmarked");
            return;
        }
    }

    // Remove flows and cached unmarkable entries whose destination left the active set.
    auto it = qwave_->flows.begin();
    while (it != qwave_->flows.end()) {
        const bool stillWanted = std::find(to.begin(), to.end(), it->address) != to.end();
        if (!stillWanted) {
            qwave_->removeSocketFromFlow(qwave_->handle, socket_, it->id, 0);
            it = qwave_->flows.erase(it);
        } else {
            ++it;
        }
    }
    qwave_->unmarkable.erase(std::remove_if(qwave_->unmarkable.begin(), qwave_->unmarkable.end(),
                                            [&to](const MediaAddress& a) {
                                                return std::find(to.begin(), to.end(), a) ==
                                                       to.end();
                                            }),
                             qwave_->unmarkable.end());

    // Add flows for newly proven destinations (marks CS5 / DSCP 40 via AudioVideo traffic type).
    for (const MediaAddress& addr : to) {
        const auto already =
            std::find_if(qwave_->flows.begin(), qwave_->flows.end(),
                         [&addr](const QwaveState::Flow& f) { return f.address == addr; });
        if (already != qwave_->flows.end()) continue;
        if (std::find(qwave_->unmarkable.begin(), qwave_->unmarkable.end(), addr) !=
            qwave_->unmarkable.end()) {
            continue;
        }

        sockaddr_in dest = socketAddress(addr);
        QOS_FLOWID flowId = 0;
        const BOOL ok =
            qwave_->addSocketToFlow(qwave_->handle, socket_, reinterpret_cast<PSOCKADDR>(&dest),
                                    QOSTrafficTypeAudioVideo, QOS_NON_ADAPTIVE_FLOW, &flowId);
        if (ok != 0 && flowId != 0) {
            qwave_->flows.push_back(QwaveState::Flow{addr, flowId});
            continue;
        }
        const DWORD addErr = GetLastError();
        noteOnce(qwave_->flowErrorLogged, LogLevel::INFO,
                 "qWave could not mark a media flow (error " + std::to_string(addErr) +
                     "); sending unmarked");
        if (addErr == ERROR_SERVICE_NOT_ACTIVE) {
            clearQwaveFlows();
            qwave_->unmarkable.clear();
            qwave_->unavailable = true;
            break;
        }
        // Cache unmarkable destinations (e.g. loopback, VPN, virtual NIC) so we
        // probe QOSAddSocketToFlow at most once per destination lifetime.
        qwave_->unmarkable.push_back(addr);
    }
}
#else
void UdpMediaSocket::setDestinations(std::span<const MediaAddress> /*to*/) {}
#endif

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
