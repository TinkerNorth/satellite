// SPDX-License-Identifier: LGPL-3.0-or-later

#include "pairing.h"
#include "core/tracked_mutex.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace {
struct PendingPair {
    std::string deviceId;
    std::string deviceName;
    std::string clientIP;
    satellite::SecretText clientPin; // the PIN the dish is showing; the operator confirms by sight
    satellite::SecretText keyHex;    // staged session key, set on Approved
    PairRequestState state = PairRequestState::Pending;
    std::chrono::steady_clock::time_point createdAt;
};

TrackedMutex g_pairMtx("pairing.requests");
std::vector<PendingPair> g_pending;

// Fired when a new request arrives so the platform can raise a native prompt.
std::function<void(const std::string&)> g_onNewRequest;
// Fired whenever pending requests change so trays stay event-driven.
std::function<void()> g_onPairChanged;

// Tight TTL: a request is a live "both screens watched now" handshake, so a
// forgotten prompt shouldn't linger.
constexpr auto kPairTtl = std::chrono::minutes(5);
// Cap so a flood of unknown devices can't push the operator's real request
// off-screen.
constexpr size_t kMaxPending = 8;
constexpr size_t kMaxRequestsPerIpWindow = 2;
constexpr auto kRateWindow = std::chrono::seconds(60);
constexpr size_t kMaxTrackedRateIps = 64;

std::unordered_map<std::string, std::vector<std::chrono::steady_clock::time_point>> g_ipRateLog;

bool allowIpRequestLocked(const std::string& clientIP, std::chrono::steady_clock::time_point now,
                          int& outRetryAfterSec) {
    outRetryAfterSec = 0;
    if (clientIP.empty()) return true;
    auto& stamps = g_ipRateLog[clientIP];
    stamps.erase(std::remove_if(stamps.begin(), stamps.end(),
                                [now](const auto& t) { return now - t >= kRateWindow; }),
                 stamps.end());
    if (stamps.size() >= kMaxRequestsPerIpWindow) {
        const auto oldest = stamps.front();
        const auto remMs =
            std::chrono::duration_cast<std::chrono::milliseconds>((oldest + kRateWindow) - now)
                .count();
        outRetryAfterSec = remMs > 0 ? static_cast<int>((remMs + 999) / 1000) : 1;
        return false;
    }
    if (g_ipRateLog.size() > kMaxTrackedRateIps) {
        for (auto it = g_ipRateLog.begin(); it != g_ipRateLog.end();) {
            if (it->first != clientIP) {
                auto& s = it->second;
                s.erase(std::remove_if(s.begin(), s.end(),
                                       [now](const auto& t) { return now - t >= kRateWindow; }),
                        s.end());
                if (s.empty()) {
                    it = g_ipRateLog.erase(it);
                    continue;
                }
            }
            ++it;
        }
        // Hard cap fallback: if still over limit under a multi-IP flood, evict oldest inactive.
        while (g_ipRateLog.size() > kMaxTrackedRateIps) {
            auto victim = g_ipRateLog.end();
            for (auto it = g_ipRateLog.begin(); it != g_ipRateLog.end(); ++it) {
                if (it->first == clientIP) continue;
                if (victim == g_ipRateLog.end() ||
                    (!it->second.empty() && !victim->second.empty() &&
                     it->second.back() < victim->second.back())) {
                    victim = it;
                }
            }
            if (victim == g_ipRateLog.end()) break;
            g_ipRateLog.erase(victim);
        }
    }
    stamps.push_back(now);
    return true;
}

bool isExpired(const PendingPair& p) {
    return std::chrono::steady_clock::now() - p.createdAt > kPairTtl;
}

void pruneLocked() {
    g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(),
                                   [](const PendingPair& p) { return isExpired(p); }),
                    g_pending.end());
}

PendingPair* findLocked(const std::string& deviceId) {
    for (auto& p : g_pending) {
        if (p.deviceId == deviceId) return &p;
    }
    return nullptr;
}

void eraseLocked(const std::string& deviceId) {
    g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(),
                                   [&](const PendingPair& p) { return p.deviceId == deviceId; }),
                    g_pending.end());
}
} // namespace

const char* pairRequestStateName(PairRequestState s) {
    switch (s) {
    case PairRequestState::None:
        return "none";
    case PairRequestState::Pending:
        return "pending";
    case PairRequestState::Approved:
        return "approved";
    case PairRequestState::Denied:
        return "denied";
    }
    return "none";
}

bool trySubmitPairRequest(const std::string& deviceId, const std::string& deviceName,
                          const std::string& clientIP, std::string_view clientPin,
                          int& outRetryAfterSec) {
    outRetryAfterSec = 0;
    std::function<void(const std::string&)> notify;
    std::function<void()> onChange;
    {
        std::lock_guard<TrackedMutex> lk(g_pairMtx);
        pruneLocked();
        const auto now = std::chrono::steady_clock::now();
        if (!allowIpRequestLocked(clientIP, now, outRetryAfterSec)) return false;

        if (auto* existing = findLocked(deviceId)) {
            // Re-tap refreshes PIN + timer in place, never two rows for one phone.
            existing->deviceName = deviceName;
            existing->clientIP = clientIP;
            existing->clientPin = clientPin;
            existing->keyHex.clear();
            existing->state = PairRequestState::Pending;
            existing->createdAt = now;
        } else {
            if (g_pending.size() >= kMaxPending) g_pending.erase(g_pending.begin());
            PendingPair p;
            p.deviceId = deviceId;
            p.deviceName = deviceName;
            p.clientIP = clientIP;
            p.clientPin = clientPin;
            p.state = PairRequestState::Pending;
            p.createdAt = now;
            g_pending.push_back(std::move(p));
        }
        notify = g_onNewRequest;
        onChange = g_onPairChanged;
    }
    // Fire outside the lock so the native UI callback can call back in safely.
    if (notify) notify(deviceId);
    if (onChange) onChange();
    return true;
}

void submitPairRequest(const std::string& deviceId, const std::string& deviceName,
                       const std::string& clientIP, std::string_view clientPin) {
    int ignoredRetry = 0;
    (void)trySubmitPairRequest(deviceId, deviceName, clientIP, clientPin, ignoredRetry);
}

bool denyPairRequest(const std::string& deviceId) {
    std::function<void()> onChange;
    bool removed = false;
    {
        std::lock_guard<TrackedMutex> lk(g_pairMtx);
        auto* p = findLocked(deviceId);
        if (p != nullptr) {
            eraseLocked(deviceId);
            removed = true;
            onChange = g_onPairChanged;
        }
    }
    if (onChange) onChange();
    return removed;
}

PairRequestState pollPairRequest(const std::string& deviceId,
                                 satellite::SecretText& outSharedKeyHex) {
    std::function<void()> onChange;
    PairRequestState result = PairRequestState::None;
    {
        std::lock_guard<TrackedMutex> lk(g_pairMtx);
        pruneLocked();

        auto* p = findLocked(deviceId);
        if (p == nullptr) return PairRequestState::None;

        if (p->state == PairRequestState::Approved) {
            outSharedKeyHex = std::move(p->keyHex);
            // Single-use: hand back the key once and forget, so a replayed poll can't
            // re-read it and a later id reuse starts clean.
            eraseLocked(deviceId);
            onChange = g_onPairChanged;
            result = PairRequestState::Approved;
        } else {
            result = p->state;
        }
    }
    if (onChange) onChange();
    return result;
}

std::vector<PairRequestView> pendingPairRequests() {
    std::lock_guard<TrackedMutex> lk(g_pairMtx);
    pruneLocked();

    std::vector<PairRequestView> out;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& p : g_pending) {
        if (p.state != PairRequestState::Pending) continue;
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(kPairTtl - (now - p.createdAt))
                .count());
        out.push_back({p.deviceId, p.deviceName, p.clientIP, std::string(p.clientPin.view()),
                       rem < 0 ? 0 : rem});
    }
    return out;
}

bool pairRequestSnapshot(const std::string& deviceId, std::string& outDeviceName,
                         std::string& outClientIP, std::string& outPin, int& outSecondsRemaining) {
    std::lock_guard<TrackedMutex> lk(g_pairMtx);
    pruneLocked();
    auto* p = findLocked(deviceId);
    if (p == nullptr || p->state != PairRequestState::Pending) return false;
    outDeviceName = p->deviceName;
    outClientIP = p->clientIP;
    outPin.assign(p->clientPin.view());
    const int rem =
        static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                             kPairTtl - (std::chrono::steady_clock::now() - p->createdAt))
                             .count());
    outSecondsRemaining = rem < 0 ? 0 : rem;
    return true;
}

bool acceptPairRequestConfirmed(const std::string& deviceId, std::string_view mintedKeyHex,
                                std::string& outDeviceName, std::string& outClientIP) {
    std::function<void()> onChange;
    bool accepted = false;
    {
        std::lock_guard<TrackedMutex> lk(g_pairMtx);
        pruneLocked();
        auto* p = findLocked(deviceId);
        if (p != nullptr && p->state == PairRequestState::Pending) {
            p->state = PairRequestState::Approved;
            p->keyHex = mintedKeyHex;
            outDeviceName = p->deviceName;
            outClientIP = p->clientIP;
            accepted = true;
            onChange = g_onPairChanged;
        }
    }
    if (onChange) onChange();
    return accepted;
}

void setPairRequestListener(std::function<void(const std::string&)> cb) {
    std::lock_guard<TrackedMutex> lk(g_pairMtx);
    g_onNewRequest = std::move(cb);
}

void setPairChangeListener(std::function<void()> cb) {
    std::lock_guard<TrackedMutex> lk(g_pairMtx);
    g_onPairChanged = std::move(cb);
}

void resetPairRequestsForTest() {
    std::lock_guard<TrackedMutex> lk(g_pairMtx);
    g_pending.clear();
    g_ipRateLog.clear();
    g_onNewRequest = nullptr;
    g_onPairChanged = nullptr;
}
