// SPDX-License-Identifier: LGPL-3.0-or-later

// Cache-line-padded lock-free pass counter used for quiescent-state reclamation
// across hot threads and fan-out hubs (even = outside pass, odd = inside pass).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace satellite::screen {

#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr size_t PASS_COUNT_LINE_BYTES = 128;
#else
inline constexpr size_t PASS_COUNT_LINE_BYTES = 64;
#endif

class PassCount {
  public:
    void enter() noexcept { count_.value.fetch_add(1, std::memory_order_seq_cst); }
    void leave() noexcept { count_.value.fetch_add(1, std::memory_order_seq_cst); }
    uint64_t now() const noexcept { return count_.value.load(std::memory_order_seq_cst); }
    bool isPast(uint64_t seen) const noexcept { return (seen & 1U) == 0 || now() != seen; }

  private:
    struct PaddedCount {
        std::atomic<uint64_t> value{0};
        std::array<uint8_t, PASS_COUNT_LINE_BYTES - sizeof(std::atomic<uint64_t>)> pad{};
    };
    PaddedCount count_{};
};

} // namespace satellite::screen
