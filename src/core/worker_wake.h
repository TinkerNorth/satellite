// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <semaphore>

namespace satellite {

#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr size_t WORKER_WAKE_LINE_BYTES = 128;
#else
inline constexpr size_t WORKER_WAKE_LINE_BYTES = 64;
#endif

class WorkerWake {
  public:
    void notify() noexcept {
        if (sleeping_.value.load(std::memory_order_seq_cst) &&
            sleeping_.value.exchange(false, std::memory_order_seq_cst)) {
            wake_.value.release();
        }
    }

    template <typename HasWork> void sleepUnless(HasWork&& hasWork) {
        sleeping_.value.store(true, std::memory_order_seq_cst);
        if (!hasWork()) wake_.value.acquire();
        sleeping_.value.store(false, std::memory_order_seq_cst);
    }

  private:
    struct PaddedSemaphore {
        std::counting_semaphore<> value{0};
        std::array<uint8_t, WORKER_WAKE_LINE_BYTES> pad{};
    };
    struct PaddedFlag {
        std::atomic<bool> value{false};
        std::array<uint8_t, WORKER_WAKE_LINE_BYTES - sizeof(std::atomic<bool>)> pad{};
    };

    PaddedSemaphore wake_{};
    PaddedFlag sleeping_{};
};

} // namespace satellite
