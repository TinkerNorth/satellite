// SPDX-License-Identifier: LGPL-3.0-or-later

// Cold-path virtual controller serial allocator & quarantine tracker for SessionService.
// Zero internal locks — all mutating methods require caller-held `service.state`.
#pragma once

#include "core/ports.h"
#include "core/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace satellite::session {

class SerialPool {
  public:
    SerialPool() = default;

    // Round-robin scan start so a just-freed serial isn't re-plugged while its
    // async PnP removal may still be in flight. Returns 1..MAX or 0 when full.
    uint32_t allocate() noexcept;
    bool claim(uint32_t serial) noexcept;
    void release(uint32_t serial) noexcept;
    void quarantine(uint32_t serial, const std::string& backend);
    void clearAllQuarantines() noexcept;
    void resetToExternalOnly() noexcept;

    // Releases any quarantined serials that their owning backend reports as settled.
    size_t releaseSettled(const std::vector<SettledSerial>& settled, ILogPort& log);

    // External (GameStream) virtual controller ownership tracking.
    void markExternalActive(uint32_t serial) noexcept;
    bool clearExternalActive(uint32_t serial) noexcept;
    bool isExternal(uint32_t serial) const noexcept;
    int externalActiveCount() const noexcept { return externalActiveControllers_; }

    int availableCount() const noexcept;
    bool isInUse(uint32_t serial) const noexcept;
    bool isQuarantined(uint32_t serial) const noexcept;

  private:
    bool inUse_[MAX_BACKEND_CONTROLLERS] = {};
    bool quarantined_[MAX_BACKEND_CONTROLLERS] = {};
    std::string quarantinedBy_[MAX_BACKEND_CONTROLLERS];
    uint32_t scanStart_ = 0U;
    bool external_[MAX_BACKEND_CONTROLLERS] = {};
    int externalActiveControllers_ = 0;
};

} // namespace satellite::session
