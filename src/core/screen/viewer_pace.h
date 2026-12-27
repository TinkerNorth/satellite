// SPDX-License-Identifier: LGPL-3.0-or-later

// How close together the host orders frames for a viewer whose decoder is slower than
// the stream (docs/contract.md, "A viewer that is behind"). Pure: time comes in with
// each call, as microseconds of the host's stream clock.
#pragma once

#include "core/screen/stream_params.h"

#include <cstdint>
#include <optional>

namespace satellite::screen {

class ViewerPace {
  public:
    static constexpr uint64_t FIRST_WAIT_US = 1'000'000;
    static constexpr uint64_t LONGEST_WAIT_US = 32'000'000;
    // The stream's own interval was kept, once BEHIND stayed off for so long after a try.
    static constexpr uint64_t KEPT_US = 5'000'000;

    explicit ViewerPace(uint32_t frameIntervalUs) noexcept
        : streamUs_(frameIntervalUs), intervalUs_(frameIntervalUs) {}

    void setPacingMode(PacingMode mode) noexcept;
    PacingMode pacingMode() const noexcept { return pacingMode_; }

    // `decode10us`: the report's field of that name, 0 when the viewer has measured none.
    void onReport(bool behind, uint16_t decode10us, uint64_t nowUs) noexcept;
    // The newest report says so: no frame is to be ordered.
    bool behind() const noexcept { return behind_; }

    // For the operator: frames are spaced out for this viewer, or were until the stream's
    // own interval was tried again, and it has not been kept yet.
    bool slowed() const noexcept { return slowed_; }

    // A frame was sent that had been ordered, and captured, at these times.
    void onFrameSent(uint64_t orderedUs, uint64_t capturedUs) noexcept;
    // Before when no frame may be ordered; nothing while the stream's own pace rules.
    std::optional<uint64_t> notBeforeUs(uint64_t nowUs) noexcept;

    uint32_t intervalUs() const noexcept { return intervalUs_; }

  private:
    void turnBehind(uint64_t nowUs) noexcept;
    void turnInTime(uint64_t nowUs) noexcept;
    void passTime(uint64_t nowUs) noexcept;

    uint64_t waitUs_ = FIRST_WAIT_US;
    uint64_t inTimeUs_ = 0;           // BEHIND is off since
    std::optional<uint64_t> triedUs_; // the stream's own interval, and not kept yet
    uint64_t lastOrderUs_ = 0;
    uint32_t streamUs_;
    uint32_t intervalUs_;
    uint32_t decodeUs_ = 0; // the newest the viewer gave since BEHIND came on; 0: none
    PacingMode pacingMode_ = PacingMode::Balanced;
    bool behind_ = false;
    bool slowed_ = false;
};

} // namespace satellite::screen
