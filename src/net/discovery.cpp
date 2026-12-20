// SPDX-License-Identifier: LGPL-3.0-or-later

// Legacy UDP broadcast beacon, fallback for senders that predate the mDNS
// responder. Toggleable at runtime; slated for removal in 2027.
#include "discovery.h"
#include "config.h"
#include "discovery_beacon.h"
#include "machine_id.h"
#include "core/tracked_mutex.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>

namespace {

std::mutex g_discMtx;
std::condition_variable g_discCv;
uint64_t g_discWakeGen = 0;

struct BeaconConfig {
    bool enabled = false;
    int discPort = 0;
    int udpPort = 0;
};

BeaconConfig readBeaconConfig() {
    const std::shared_ptr<const Config> snapshot = g_configStore->current();
    BeaconConfig cfg;
    cfg.enabled = snapshot->discoveryBroadcastEnabled;
    cfg.discPort = snapshot->discPort;
    cfg.udpPort = snapshot->udpPort;
    return cfg;
}

void logBeaconSwitch(bool enabled) {
    logMsg(LogLevel::INFO, "discovery",
           enabled ? "Legacy UDP broadcast beacon enabled"
                   : "Legacy UDP broadcast beacon disabled; mDNS responder still active");
}

// pairPort / httpPort both carry the single HTTPS client API port.
void sendBeacon(SOCKET sock, sockaddr_in& dest, const char* hostname, const BeaconConfig& cfg,
                const std::string& machineId) {
    dest.sin_port = htons(static_cast<uint16_t>(cfg.discPort));
    const std::string beacon = buildDiscoveryBeacon(hostname, cfg.udpPort, DEFAULT_CLIENT_PORT,
                                                    DEFAULT_CLIENT_PORT, machineId);
    sendto(sock, beacon.c_str(), static_cast<int>(beacon.size()), 0,
           reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
}

} // namespace

void discoveryThread() {
    ScopedThreadRole role(ThreadRole::Background);
    if (!netInit()) return;

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        netShutdown();
        return;
    }
    const int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast),
               sizeof(bcast));

    char hostname[256] = {};
    netGetHostname(hostname, sizeof(hostname));

    // Stable per-install id: outlives DHCP lease changes, so the dish keys its
    // remembered-satellite entry on this instead of the mutable IP.
    const std::string machineId = ensureMachineId();

    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = INADDR_BROADCAST;

    // Thread runs for the process lifetime even when disabled, so flipping the
    // config flag hot-resumes broadcasting while consuming zero wakeups at idle.
    bool announced = false;
    while (g_appRunning) {
        uint64_t seenGen = 0;
        {
            std::lock_guard<std::mutex> lk(g_discMtx);
            seenGen = g_discWakeGen;
        }
        const BeaconConfig cfg = readBeaconConfig();
        if (cfg.enabled != announced) {
            logBeaconSwitch(cfg.enabled);
            announced = cfg.enabled;
        }
        if (cfg.enabled) sendBeacon(sock, dest, hostname, cfg, machineId);

        std::unique_lock<std::mutex> lk(g_discMtx);
        const auto woke = [&] { return !g_appRunning || g_discWakeGen != seenGen; };
        if (cfg.enabled) {
            g_discCv.wait_for(lk, std::chrono::seconds(2), woke);
        } else {
            g_discCv.wait(lk, woke);
        }
    }

    closesocket(sock);
    netShutdown();
}

void wakeDiscovery() {
    {
        std::lock_guard<std::mutex> lk(g_discMtx);
        ++g_discWakeGen;
    }
    g_discCv.notify_all();
}
