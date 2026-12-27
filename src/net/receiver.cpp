// SPDX-License-Identifier: LGPL-3.0-or-later

// Hot loop is allocation-free and lock-free per gamepad packet; keep it so.
#include "receiver.h"
#include "inner_dispatch.h"
#include "receive_wake.h"
#include "crypto.h"
#include "session_crypto.h"
#include "core/byte_order.h"
#include "core/session_service.h"
#include "core/tracked_mutex.h"
#include "core/unknown_token_log.h"
#include "adapters/client_adapter.h"
#include "app/wire_stats.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <semaphore>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <avrt.h> // MMCSS: AvSetMmThreadCharacteristics for the RX thread
#endif

using satellite::g_wire;
using satellite::readBE32;

namespace {

// Minimum packet: header(8) + inner_header(4) + tag(16) = 28 bytes.
constexpr int MIN_DATAGRAM_BYTES = HEADER_SIZE + INNER_HEADER_SIZE + AUTH_TAG_SIZE;
constexpr int REBIND_RETRY_MS = 1000;
constexpr int RECV_BUFFER_BYTES = 65536;
// DSCP EF (46) << 2: the lowest-latency class a router honours.
constexpr int TOS_EXPEDITED = 0xB8;
constexpr uint16_t GAMEPAD_DATA_MIN_LEN = 1 + INPUT_WIRE_PAYLOAD_BYTES_V1;

ReceiveWake g_receiveWake;
std::atomic<bool> g_maintSleeping{false};
std::mutex g_rebindMtx;
std::condition_variable g_rebindCv;
std::mutex g_listenCbMtx;
std::function<void()> g_listeningStateCb;

std::counting_semaphore<>& maintWake() {
    static std::counting_semaphore<> sem{0};
    return sem;
}

void notifyListeningStateChanged() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(g_listenCbMtx);
        cb = g_listeningStateCb;
    }
    if (cb) cb();
}

void reportUnknownTokenTraffic(satellite::UnknownTokenLog& unknownTokens) {
    const uint64_t dropped = g_wire.rxUnknownToken.load(std::memory_order_relaxed);
    const uint32_t sender = g_wire.rxUnknownTokenSender.load(std::memory_order_relaxed);
    const satellite::UnknownTokenLogLine line =
        unknownTokens.observe(dropped, sender, std::chrono::steady_clock::now());
    if (!line.message.empty()) logMsg(line.level, "receiver", line.message);
}

// Session maintenance off the hot path: the motor-state tick every
// MAINTENANCE_TICK_MS, the idle-input re-publish and the backend's driver
// recheck on the same tick, the reaper once a second.
int64_t unixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void maintenanceLoop(SessionService& svc) {
    ScopedThreadRole role(ThreadRole::Maintenance);
    const int tickMs = MAINTENANCE_TICK_MS;
    int sinceReapMs = 0;
    uint64_t lastObservedUnknown = g_wire.rxUnknownToken.load(std::memory_order_seq_cst);
    satellite::UnknownTokenLog unknownTokens;
    while (g_appRunning.load(std::memory_order_seq_cst)) {
        const bool hasSessions = svc.hasActiveSessions();
        const uint64_t droppedNow = g_wire.rxUnknownToken.load(std::memory_order_seq_cst);
        const bool unknownActive = unknownTokens.active() || droppedNow != lastObservedUnknown;

        if (!hasSessions && !unknownActive) {
            while (maintWake().try_acquire()) {}
            g_maintSleeping.store(true, std::memory_order_seq_cst);
            const bool stillIdle =
                g_appRunning.load(std::memory_order_seq_cst) && !svc.hasActiveSessions() &&
                g_wire.rxUnknownToken.load(std::memory_order_seq_cst) == lastObservedUnknown;
            if (stillIdle) maintWake().acquire();
            g_maintSleeping.store(false, std::memory_order_seq_cst);
            sinceReapMs = 0;
            continue;
        }

        if (!hasSessions) {
            lastObservedUnknown = droppedNow;
            reportUnknownTokenTraffic(unknownTokens);
            if (!unknownTokens.active()) continue;
            while (maintWake().try_acquire()) {}
            g_maintSleeping.store(true, std::memory_order_seq_cst);
            if (g_appRunning.load(std::memory_order_seq_cst) && !svc.hasActiveSessions()) {
                static_cast<void>(maintWake().try_acquire_for(std::chrono::seconds(1)));
            }
            g_maintSleeping.store(false, std::memory_order_seq_cst);
            continue;
        }

        while (maintWake().try_acquire()) {}
        g_maintSleeping.store(true, std::memory_order_seq_cst);
        if (g_appRunning.load(std::memory_order_seq_cst)) {
            static_cast<void>(maintWake().try_acquire_for(std::chrono::milliseconds(tickMs)));
        }
        g_maintSleeping.store(false, std::memory_order_seq_cst);
        if (!g_appRunning.load(std::memory_order_seq_cst)) break;

        svc.refreshRumble();
        svc.refreshIdleInput();
        svc.recheckDrivers();
        sinceReapMs += tickMs;
        if (sinceReapMs < 1000) continue;
        sinceReapMs = 0;
        svc.sampleInputActivity(unixMs());
        const int reaped = svc.reapTimedOut();
        if (reaped > 0) {
            g_wire.sessionsReaped.fetch_add(static_cast<uint64_t>(reaped),
                                            std::memory_order_relaxed);
        }
        lastObservedUnknown = g_wire.rxUnknownToken.load(std::memory_order_seq_cst);
        reportUnknownTokenTraffic(unknownTokens);
    }
}

#ifdef _WIN32
// Register with MMCSS under the "Games" task, the OS-sanctioned low-latency
// scheduling class. Fall back to HIGHEST priority if MMCSS is unavailable and
// let the OS scheduler pick cores freely rather than pinning to logical core 0
// (which competes with DPCs/ISRs). Reverted at thread exit.
HANDLE raiseReceiverPriority() {
    DWORD mmcssTaskIndex = 0;
    HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Games", &mmcssTaskIndex);
    if (mmcssHandle == nullptr) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); }
    return mmcssHandle;
}

void restoreReceiverPriority(HANDLE mmcssHandle) {
    if (mmcssHandle != nullptr) AvRevertMmThreadCharacteristics(mmcssHandle);
}
#endif

int configuredUdpPort() { return g_configStore->udpPort(); }

// A bound, tuned receive socket, or INVALID_SOCKET with the failure logged
// once per outage; the caller retries until the port is free.
SOCKET openReceiverSocket(int port, bool& bindErrorLogged) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        if (!bindErrorLogged) {
            logMsg(LogLevel::ERR, "receiver", "Failed to create UDP socket; retrying");
            bindErrorLogged = true;
        }
        return INVALID_SOCKET;
    }
    netDisableUdpConnReset(sock);

    // Every path that binds the port comes here: the start, and each new try while another
    // program holds it, which takes the port the dashboard says by then.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = INADDR_ANY;
    if (!netClaimPortAlone(sock) ||
        bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        if (!bindErrorLogged) {
            logMsg(LogLevel::ERR, "receiver",
                   "Failed to bind UDP port " + std::to_string(port) + "; retrying");
            bindErrorLogged = true;
        }
        closesocket(sock);
        return INVALID_SOCKET;
    }
    bindErrorLogged = false;

    const int rcvBuf = RECV_BUFFER_BYTES;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
    const int tos = TOS_EXPEDITED;
    setsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof(tos));
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE) && defined(NET_SERVICE_TYPE_VO)
    // Mark interactive input/voice class on macOS so Wi-Fi WMM maps directly to AC_VO.
    const int svcType = NET_SERVICE_TYPE_VO;
    setsockopt(sock, SOL_SOCKET, SO_NET_SERVICE_TYPE, reinterpret_cast<const char*>(&svcType),
               sizeof(svcType));
#endif
#ifdef _WIN32
    // Non-blocking UDP socket so outbound sendto() on ClientTx never blocks when
    // the kernel send buffer fills; receiveLoop uses WSAPoll for idle blocking.
    (void)netSetNonBlocking(sock, true);
#endif
    return sock;
}

// The dashboard's counters start over with every bind.
void resetReceiverCounters() {
    g_packetCount.store(0, std::memory_order_relaxed);
    g_submitOk.store(0, std::memory_order_relaxed);
    g_submitFail.store(0, std::memory_order_relaxed);
    g_lastLoopUs.store(0, std::memory_order_relaxed);
    g_maxLoopUs.store(0, std::memory_order_relaxed);
    g_decryptFail.store(0, std::memory_order_relaxed);
    g_replayDrop.store(0, std::memory_order_relaxed);
    g_senderIP.store(0);
    g_wire.reset();
}

// Hot path only: loop latency and the submit outcome, gamepad frames alone.
// The high-water mark is per-thread: the cross-thread CAS on g_maxLoopUs is
// skipped on the ~99% of packets below the running peak. The atomic still
// reflects the global max since every thread raising its own mark pushes it.
inline void recordGamepadLoop(std::chrono::steady_clock::time_point t0, bool ok,
                              uint64_t& localMaxUs) {
    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    g_lastLoopUs.store(us, std::memory_order_relaxed);
    if (us > localMaxUs) {
        localMaxUs = us;
        uint64_t prev = g_maxLoopUs.load(std::memory_order_relaxed);
        while (us > prev &&
               !g_maxLoopUs.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {}
    }
    if (ok) {
        g_submitOk.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_submitFail.fetch_add(1, std::memory_order_relaxed);
    }
}

// One datagram, in place: the outer header names the session and the counter,
// the payload is decrypted where it landed, and the inner header names the
// message. Every drop counts once. One function on purpose: this is the hot
// path, and its steps read best in the order the bytes are consumed.
inline void handleDatagram(SessionService& svc, uint8_t* buf, int n, const sockaddr_in& sender,
                           uint64_t& localMaxUs) {
    const auto t0 = std::chrono::steady_clock::now();
    const uint32_t token = readBE32(buf);
    const uint32_t counter = readBE32(buf + 4);

    // Look up connection key.
    CryptoKey key;
    uint32_t lastCounter = 0;
    bool seenCounter = false;
    int slotHint = -1;
    if (!svc.getDecryptInfo(token, key, lastCounter, &seenCounter, &slotHint)) {
        g_wire.rxUnknownToken.fetch_add(1, std::memory_order_seq_cst);
        g_wire.rxUnknownTokenSender.store(sender.sin_addr.s_addr, std::memory_order_relaxed);
        wakeMaintenance();
        return;
    }

    // Replay protection.
    if (seenCounter && counter <= lastCounter) {
        g_replayDrop.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // In-place decrypt: libsodium chacha20-poly1305 supports `m == c`
    // overlap, saving a second datagram-sized stack buffer.
    uint8_t* plaintext = buf + HEADER_SIZE;
    const auto ctLen = static_cast<size_t>(n - HEADER_SIZE);
    unsigned long long ptLen = 0;
    if (!decryptPacket(key.data(), CRYPTO_DIR_CLIENT_TO_SERVER, counter, token, plaintext, ctLen,
                       plaintext, &ptLen)) {
        g_decryptFail.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // Sender address as uint32 (network byte order): no inet_ntop, no
    // std::string alloc on the hot path. SessionService refreshes the
    // human-readable cache only when this value changes.
    const uint32_t senderIPv4 = sender.sin_addr.s_addr;
    const uint16_t senderPort = ntohs(sender.sin_port);

    InnerHeader inner;
    if (!parseInnerHeader(plaintext, static_cast<size_t>(ptLen), inner)) {
        g_wire.rxMalformed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint8_t* payload = plaintext + INNER_HEADER_SIZE;

    // Fast path: MSG_GAMEPAD_DATA hits the fused lock-free entry.
    DispatchResult dr;
    if (inner.msgType == MSG_GAMEPAD_DATA && inner.msgLen >= GAMEPAD_DATA_MIN_LEN) {
        const uint8_t ctrlIdx = payload[0];
        const InputReport input = decodeInputReport(payload + 1, inner.msgLen - 1u);
        dr.wasGamepadData = true;
        dr.gamepadOk = svc.handleGamepadDataAndUpdate(token, counter, senderIPv4, senderPort,
                                                      ctrlIdx, input, slotHint, t0);
    } else {
        svc.updatePostDecryptV4(token, counter, senderIPv4, senderPort, slotHint, t0);
        dr = dispatchInnerMessage(svc, token, inner.msgType, payload, inner.msgLen);
        g_wire.recordInbound(inner.msgType, dr.handled);
        if (dr.carriedScreenEpoch) g_wire.recordScreenHeartbeat();
    }
    if (dr.wasGamepadData) recordGamepadLoop(t0, dr.gamepadOk, localMaxUs);

    g_packetCount.fetch_add(1, std::memory_order_relaxed);
    if ((g_packetCount.load(std::memory_order_relaxed) & 0xFFU) == 0U) {
        g_senderIP.store(senderIPv4);
    }
}

// Receives until the app stops. One MTU-sized datagram per read (header +
// ciphertext + tag): it used to be 256, which fit every control message; the
// audio streams need room for a 20 ms Opus packet, and a short read would
// truncate the tag and fail the AEAD rather than degrade.
void receiveLoop(SessionService& svc, SOCKET sock) {
    uint64_t localMaxUs = 0;
    while (g_appRunning) {
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = sock;
        pfd.events = POLLIN;
        const int ready = WSAPoll(&pfd, 1U, 100);
        if (ready <= 0) {
            if (!g_appRunning) break;
            continue;
        }
        if ((static_cast<unsigned>(pfd.revents) & static_cast<unsigned>(POLLNVAL)) != 0U) break;
        while (g_appRunning) {
            sockaddr_in sender{};
            socklen_t slen = sizeof(sender);
            uint8_t buf[UDP_DATAGRAM_MAX_BYTES];
            const int n =
                static_cast<int>(recvfrom(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                          reinterpret_cast<sockaddr*>(&sender), &slen));
            if (n < MIN_DATAGRAM_BYTES) {
                if (!g_appRunning) break;
                if (n < 0) {
                    const int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK) break;
                    continue;
                }
                g_wire.rxRunt.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            handleDatagram(svc, buf, n, sender, localMaxUs);
        }
#else
        sockaddr_in sender{};
        socklen_t slen = sizeof(sender);
        uint8_t buf[UDP_DATAGRAM_MAX_BYTES];
        const int n = static_cast<int>(recvfrom(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                                reinterpret_cast<sockaddr*>(&sender), &slen));
        if (n < MIN_DATAGRAM_BYTES) {
            // Shutdown wakes blocking recvfrom with a 0-byte self-datagram;
            // exit immediately without counting it as a runt.
            if (!g_appRunning) break;
            // A timeout or a transient error reads as -1 and is not a runt.
            if (n >= 0) g_wire.rxRunt.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        handleDatagram(svc, buf, n, sender, localMaxUs);
#endif
    }
}

// Close sessions while the socket is still usable so the best-effort
// close-notify (reason=shutdown) can ride out before teardown.
void stopListening(SessionService& svc, ClientAdapter& client, SOCKET sock, std::thread& reaper) {
    g_listening = false;
    notifyListeningStateChanged();
    svc.closeAllSessions(CLOSE_REASON_SHUTDOWN);
    client.flush();
    client.setSocket(INVALID_SOCKET);
    closesocket(sock);
    g_listeningPort = 0;
    wakeMaintenance();
    blockingRegion("thread.join");
    reaper.join();
}

} // namespace

void receiverThread(SessionService& svc, ClientAdapter& client) {
    ScopedThreadRole role(ThreadRole::Receive);
#ifdef _WIN32
    HANDLE mmcssHandle = raiseReceiverPriority();
#endif

    // Outer loop exists only to re-bind: on a socket/bind failure, log once,
    // wait, and retry until the UDP port is available.
    bool bindErrorLogged = false;
    while (g_appRunning) {
        const int port = configuredUdpPort();
        SOCKET sock = openReceiverSocket(port, bindErrorLogged);
        if (sock == INVALID_SOCKET) {
            std::unique_lock<std::mutex> lk(g_rebindMtx);
            g_rebindCv.wait_for(lk, std::chrono::milliseconds(REBIND_RETRY_MS),
                                [] { return !g_appRunning.load(); });
            continue;
        }
        client.setSocket(sock);
        g_receiveWake.arm(sock, static_cast<uint16_t>(port));
        g_listeningPort = static_cast<uint16_t>(port);
        logMsg(LogLevel::INFO, "receiver", "Listening on UDP port " + std::to_string(port));
        g_listening = true;
        notifyListeningStateChanged();
        resetReceiverCounters();

        std::thread reaper(maintenanceLoop, std::ref(svc));
        receiveLoop(svc, sock);
        g_receiveWake.disarm();
        stopListening(svc, client, sock, reaper);
    }

#ifdef _WIN32
    restoreReceiverPriority(mmcssHandle);
#endif
}

void wakeMaintenance() noexcept {
    if (g_maintSleeping.exchange(false, std::memory_order_seq_cst)) maintWake().release();
}

void setListeningStateCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(g_listenCbMtx);
    g_listeningStateCb = std::move(cb);
}

void wakeReceiver() {
    { std::lock_guard<std::mutex> lk(g_rebindMtx); }
    g_rebindCv.notify_all();
    wakeMaintenance();
    g_receiveWake.wake();
}

#ifdef SATELLITE_BUILD_TESTS
void runMaintenanceLoopForTest(SessionService& svc) { maintenanceLoop(svc); }
#endif
