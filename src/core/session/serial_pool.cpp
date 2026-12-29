// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/session/serial_pool.h"

#include <cstring>

namespace satellite::session {

uint32_t SerialPool::allocate() noexcept {
    for (size_t step = 0; step < MAX_BACKEND_CONTROLLERS; ++step) {
        const size_t i = (scanStart_ + step) % MAX_BACKEND_CONTROLLERS;
        if (!inUse_[i] && !quarantined_[i]) {
            inUse_[i] = true;
            scanStart_ = static_cast<uint32_t>((i + 1) % MAX_BACKEND_CONTROLLERS);
            return static_cast<uint32_t>(i + 1); // 1-based
        }
    }
    return 0U;
}

bool SerialPool::claim(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    if (inUse_[serial - 1] || quarantined_[serial - 1]) return false;
    inUse_[serial - 1] = true;
    return true;
}

void SerialPool::release(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    inUse_[serial - 1] = false;
}

void SerialPool::quarantine(uint32_t serial, const std::string& backend) {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    inUse_[serial - 1] = false;
    quarantined_[serial - 1] = true;
    quarantinedBy_[serial - 1] = backend;
}

void SerialPool::clearAllQuarantines() noexcept {
    std::memset(quarantined_, 0, sizeof(quarantined_));
}

void SerialPool::resetToExternalOnly() noexcept {
    for (size_t i = 0; i < MAX_BACKEND_CONTROLLERS; ++i) { inUse_[i] = external_[i]; }
    clearAllQuarantines();
}

size_t SerialPool::releaseSettled(const std::vector<SettledSerial>& settled, ILogPort& log) {
    size_t freed = 0;
    for (const SettledSerial& s : settled) {
        const uint32_t serial = s.serial;
        if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) continue;
        if (!quarantined_[serial - 1]) continue;
        if (quarantinedBy_[serial - 1] != s.backend) continue;
        quarantined_[serial - 1] = false;
        ++freed;
        log.logMsg(LogLevel::INFO, "service",
                   "Serial " + std::to_string(serial) +
                       "'s unplug has since been seen through; the serial is free again");
    }
    return freed;
}

void SerialPool::markExternalActive(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return;
    external_[serial - 1] = true;
    ++externalActiveControllers_;
}

bool SerialPool::clearExternalActive(uint32_t serial) noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    if (!external_[serial - 1]) return false;
    external_[serial - 1] = false;
    --externalActiveControllers_;
    return true;
}

bool SerialPool::isExternal(uint32_t serial) const noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    return external_[serial - 1];
}

int SerialPool::availableCount() const noexcept {
    int slots = 0;
    for (size_t i = 0; i < MAX_BACKEND_CONTROLLERS; ++i) {
        if (!inUse_[i] && !quarantined_[i]) ++slots;
    }
    return slots;
}

bool SerialPool::isInUse(uint32_t serial) const noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    return inUse_[serial - 1];
}

bool SerialPool::isQuarantined(uint32_t serial) const noexcept {
    if (serial == 0U || serial > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) return false;
    return quarantined_[serial - 1];
}

} // namespace satellite::session
