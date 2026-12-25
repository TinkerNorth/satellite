// SPDX-License-Identifier: LGPL-3.0-or-later

// How many frames a stream sent in the last second. Counted when it is read: on a
// still screen no frame comes to bring the figure down.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace satellite::screen {

// One writer, the send thread; read on any. Relaxed: a figure for a person, which may
// be a frame off while one is sent.
class SentFrames {
  public:
    // More than any display shows in a second.
    static constexpr size_t MOST = 1024;

    void onFrameSent(uint64_t nowUs) noexcept {
        sentUs_[next_].store(nowUs + 1, std::memory_order_relaxed);
        next_ = (next_ + 1) % MOST;
    }
    uint32_t inLastSecond(uint64_t nowUs) const noexcept {
        uint32_t count = 0;
        for (const std::atomic<uint64_t>& slot : sentUs_) {
            const uint64_t sentUs = slot.load(std::memory_order_relaxed);
            if (sentUs != 0 && nowUs + 1 < sentUs + 1'000'000) count++;
        }
        return count;
    }

  private:
    std::array<std::atomic<uint64_t>, MOST> sentUs_{}; // plus one; 0: none
    size_t next_ = 0;
};

} // namespace satellite::screen
