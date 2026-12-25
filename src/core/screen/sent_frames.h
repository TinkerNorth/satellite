// SPDX-License-Identifier: LGPL-3.0-or-later

// How many frames a stream sent in the last second, and how much they came to. Counted
// when it is read: on a still screen no frame comes to bring the figures down.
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

    // `bytes`: all of the frame's datagrams, its parity with it.
    void onFrameSent(uint64_t nowUs, uint32_t bytes) noexcept {
        frames_[next_].bytes.store(bytes, std::memory_order_relaxed);
        frames_[next_].sentUs.store(nowUs + 1, std::memory_order_relaxed);
        next_ = (next_ + 1) % MOST;
    }
    uint32_t inLastSecond(uint64_t nowUs) const noexcept {
        uint32_t count = 0;
        for (const Frame& frame : frames_) count += isRecent(frame, nowUs) ? 1 : 0;
        return count;
    }
    uint64_t bitsInLastSecond(uint64_t nowUs) const noexcept {
        uint64_t bytes = 0;
        for (const Frame& frame : frames_) {
            if (isRecent(frame, nowUs)) bytes += frame.bytes.load(std::memory_order_relaxed);
        }
        return bytes * 8;
    }

  private:
    struct Frame {
        std::atomic<uint64_t> sentUs{0}; // plus one; 0: none
        std::atomic<uint32_t> bytes{0};
    };
    static bool isRecent(const Frame& frame, uint64_t nowUs) noexcept {
        const uint64_t sentUs = frame.sentUs.load(std::memory_order_relaxed);
        return sentUs != 0 && nowUs + 1 < sentUs + 1'000'000;
    }
    std::array<Frame, MOST> frames_{};
    size_t next_ = 0;
};

} // namespace satellite::screen
