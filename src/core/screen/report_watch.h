// SPDX-License-Identifier: LGPL-3.0-or-later

// No reports, no frames (docs/contract.md, "Loss"). Pure: time comes in with each call,
// as microseconds of the host's stream clock.
#pragma once

#include <cstdint>
#include <optional>

namespace satellite::screen {

class ReportWatch {
  public:
    static constexpr uint64_t WITHOUT_US = 250'000;

    // The stream's address is proven: the first report is awaited from here. The proof
    // took a round trip, and it is the measure until reports give one.
    void start(uint64_t nowUs, uint32_t proofTookUs) noexcept {
        sinceUs_ = nowUs;
        proofTookUs_ = proofTookUs;
    }
    void onReport(uint64_t nowUs) noexcept { sinceUs_ = nowUs; }

    // When frames stop unless a report comes first.
    uint64_t stopsUs(std::optional<uint32_t> roundTripUs) const noexcept {
        return sinceUs_ + WITHOUT_US + roundTripUs.value_or(proofTookUs_);
    }
    bool stopped(uint64_t nowUs, std::optional<uint32_t> roundTripUs) const noexcept {
        return nowUs > stopsUs(roundTripUs);
    }

  private:
    uint64_t sinceUs_ = 0;
    uint32_t proofTookUs_ = 0;
};

} // namespace satellite::screen
