// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure ended-stream audit & lapse-timer sub-domain for ScreenDomain.
#pragma once

#include "core/screen/screen_domain_types.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace satellite::screen {

class EndedStreamLog {
  public:
    void record(DeviceRef device, uint32_t streamId, EndReason reason, EndedWhat what,
                std::optional<AppRef> currentApp, uint32_t currentEpoch);
    bool clearForDevice(DeviceRef device);
    void stampEpoch(uint32_t epoch) noexcept;
    bool expire(uint64_t nowUs);
    std::optional<uint64_t> nextDueUs() const noexcept;
    std::optional<ScreenView::Ended> latestFor(DeviceRef caller) const noexcept;
    bool namesApp(AppRef app) const noexcept;
    const std::vector<EndedStreamRecord>& records() const noexcept { return ended_; }

  private:
    struct EndedEntry {
        DeviceRef device = 0U;
        uint32_t streamId = 0U;
        EndReason reason = EndReason::None;
        EndedWhat what = EndedWhat::Picture;
        std::optional<AppRef> app;
        uint32_t epoch = 0U;
        uint64_t lapsesAtUs = 0ULL;
    };

    std::vector<EndedEntry> endedEntries_;
    std::vector<EndedStreamRecord> ended_; // Mirrored public projection slice
};

} // namespace satellite::screen
