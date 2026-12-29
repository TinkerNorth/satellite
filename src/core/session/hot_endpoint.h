// SPDX-License-Identifier: LGPL-3.0-or-later

// Shared lock-free HotTable endpoint resolution helpers for BackendFeedbackRouter
// and OutboundAudioRouter. Zero locks, zero heap allocations.
#pragma once

#include "core/hot_table.h"
#include "core/ports.h"
#include "core/types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace satellite::session {

inline constexpr int AUDIO_READ_ATTEMPTS = 64;

struct AudioTarget {
    uint32_t gen = 0;
    uint16_t caps = 0;
};

enum class EndpointRead : uint8_t { Bound, Unbound, Changing };

inline int64_t wallClockMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline uint32_t packMotors(const RumbleReport& report) noexcept {
    return static_cast<uint32_t>(report.strongMagnitude) |
           (static_cast<uint32_t>(report.weakMagnitude) << 16U);
}

inline bool readAudioTarget(const HotTable& hotTable, uint32_t serial, AudioTarget& out) noexcept {
    if (serial == 0 || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    for (int attempt = 0; attempt < AUDIO_READ_ATTEMPTS; attempt++) {
        const uint32_t owner = hotTable.padOwners[serial].load(std::memory_order_acquire);
        const int slot = hotOwnerSlot(owner);
        const uint8_t ctrlIdx = hotOwnerIndex(owner);
        if (slot < 0 || slot >= MAX_SESSIONS || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) return false;
        const HotSlot& hot = hotTable.slots[static_cast<size_t>(slot)];
        uint32_t word = 0;
        uint32_t info = 0;
        uint32_t gen = 0;
        const bool stable = hot.read([&] {
            word = hot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
            info = hot.padInfo[ctrlIdx].load(std::memory_order_relaxed);
            gen = hot.padGen[ctrlIdx].load(std::memory_order_relaxed);
        });
        if (!stable) {
            std::this_thread::yield();
            continue;
        }
        if ((word & HOT_CTRL_ACTIVE) == 0 || (word & HOT_CTRL_SERIAL_MASK) != serial) return false;
        out.gen = gen;
        out.caps = hotPadCaps(info);
        return true;
    }
    return false;
}

inline EndpointRead readAudioEndpoint(HotTable& hotTable, uint32_t serial, uint32_t gen,
                                      SessionEndpoint& to, uint8_t& ctrlIdx) noexcept {
    const uint32_t owner = hotTable.padOwners[serial].load(std::memory_order_acquire);
    const int slot = hotOwnerSlot(owner);
    ctrlIdx = hotOwnerIndex(owner);
    if (slot < 0 || slot >= MAX_SESSIONS || ctrlIdx >= MAX_CONTROLLERS_PER_CONN) {
        return EndpointRead::Unbound;
    }
    HotSlot& hot = hotTable.slots[static_cast<size_t>(slot)];
    uint32_t token = 0;
    uint32_t word = 0;
    uint32_t padGen = 0;
    const bool stable = hot.read([&] {
        token = hot.token.load(std::memory_order_relaxed);
        word = hot.ctrl[ctrlIdx].load(std::memory_order_relaxed);
        padGen = hot.padGen[ctrlIdx].load(std::memory_order_relaxed);
        hot.loadKey(to.key);
    });
    if (!stable) return EndpointRead::Changing;
    const bool bound = token != 0 && (word & HOT_CTRL_ACTIVE) != 0 &&
                       (word & HOT_CTRL_SERIAL_MASK) == serial && padGen == gen;
    if (!bound) return EndpointRead::Unbound;
    to.token = token;
    to.slot = &hot;
    return EndpointRead::Bound;
}

} // namespace satellite::session
