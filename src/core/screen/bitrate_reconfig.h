// SPDX-License-Identifier: LGPL-3.0-or-later

// Bitrate-reconfigure hysteresis shared across all hardware video encoders.
// Prevents per-frame NVENC/AMF/oneVPL/MFT/VA-API/VideoToolbox reconfigure
// thrashing during smooth bitrate ramps while still reacting promptly to real
// rate changes (>= 5% delta AND >= 250 ms elapsed).
#pragma once

#include <chrono>
#include <cstdint>

namespace satellite::screen {

class BitrateReconfigGate {
  public:
    static constexpr uint64_t MIN_CHANGE_DENOM = 20ULL; // 1/20 = 5%
    static constexpr uint64_t MIN_INTERVAL_US = 250'000ULL;

    static uint64_t steadyNowUs() noexcept {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    bool shouldReconfigure(uint64_t currentBps, uint64_t nextBps, uint64_t nowUs) const noexcept {
        if (nextBps == 0ULL) return false;
        if (currentBps == 0ULL) return true;
        const uint64_t diff =
            (currentBps > nextBps) ? (currentBps - nextBps) : (nextBps - currentBps);
        if (diff * MIN_CHANGE_DENOM < currentBps) return false;
        if (lastReconfigUs_ != 0ULL && nowUs < lastReconfigUs_ + MIN_INTERVAL_US) return false;
        return true;
    }

    void record(uint64_t nowUs) noexcept { lastReconfigUs_ = nowUs; }
    void reset() noexcept { lastReconfigUs_ = 0ULL; }

  private:
    uint64_t lastReconfigUs_ = 0ULL;
};

} // namespace satellite::screen
