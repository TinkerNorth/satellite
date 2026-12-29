// SPDX-License-Identifier: LGPL-3.0-or-later

// Lock-free, zero-hot-allocation, single-writer / multi-reader cursor shape ring.
// Safe for arbitrary concurrent reader threads (e.g., 2..16 WinEncodePipeline threads)
// against one producer thread (WinDisplayCaptureHub::captureLoop) with zero mutexes
// and zero per-update heap allocation.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <thread>

namespace satellite::screen {

inline constexpr size_t CURSOR_SHAPE_RING_SLOTS = 4U;
// Matches D3D11Converter's 256x256 BGRA8 cursor texture ceiling (256 KiB per slot).
inline constexpr size_t MAX_CURSOR_SHAPE_BYTES = size_t{256} * 256U * 4U;

// Pre-allocated reader-owned snapshot buffer (allocate once on control thread before
// entering the hot encode loop so copyIfNewer performs zero heap allocations).
struct CursorShapeCopy {
    uint64_t generation = 0ULL;
    uint8_t kind = 0U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t pitch = 0U;
    uint32_t byteSize = 0U;
    std::array<uint8_t, MAX_CURSOR_SHAPE_BYTES> bytes{};

    [[nodiscard]] std::span<const uint8_t> span() const noexcept {
        return {bytes.data(), byteSize};
    }
};

// Fixed 4-slot single-writer / multi-reader ring using per-slot Dekker seq_cst
// state (odd = writer claiming/writing, even = published generation) + activeReaders.
class CursorShapeRing {
  public:
    CursorShapeRing() = default;
    CursorShapeRing(const CursorShapeRing&) = delete;
    CursorShapeRing& operator=(const CursorShapeRing&) = delete;

    // Producer-only (single writer thread). Zero heap allocations, zero locks.
    // Returns false if data is empty or exceeds MAX_CURSOR_SHAPE_BYTES.
    bool publish(uint8_t kind, uint32_t width, uint32_t height, uint32_t pitch,
                 std::span<const uint8_t> data) noexcept {
        if (data.empty() || data.size() > MAX_CURSOR_SHAPE_BYTES) { return false; }

        const uint32_t curLatest = latestSlot_.load(std::memory_order_relaxed);
        uint32_t victim = static_cast<uint32_t>((writeCursor_ + 1U) % CURSOR_SHAPE_RING_SLOTS);
        for (size_t i = 0U; i < CURSOR_SHAPE_RING_SLOTS; ++i) {
            const auto cand =
                static_cast<uint32_t>((writeCursor_ + 1U + i) % CURSOR_SHAPE_RING_SLOTS);
            if (nextGen_ > 0ULL && cand == curLatest) { continue; }
            if (slots_[cand].activeReaders.load(std::memory_order_relaxed) == 0U) {
                victim = cand;
                break;
            }
        }
        if (nextGen_ > 0ULL && victim == curLatest) {
            victim = static_cast<uint32_t>((curLatest + 1U) % CURSOR_SHAPE_RING_SLOTS);
        }
        writeCursor_ = victim;

        Slot& slot = slots_[victim];
        const uint64_t nextGen = ++nextGen_;
        // Dekker W1: publish odd state with seq_cst so no new reader may enter this slot.
        slot.state.store((nextGen << 1U) | 1ULL, std::memory_order_seq_cst);
        // Dekker W2: drain any readers that entered before observing the odd state.
        while (slot.activeReaders.load(std::memory_order_seq_cst) != 0U) {
            std::this_thread::yield();
        }

        slot.kind = kind;
        slot.width = width;
        slot.height = height;
        slot.pitch = pitch;
        slot.byteSize = static_cast<uint32_t>(data.size());
        std::memcpy(slot.bytes.data(), data.data(), data.size());

        // Publish even generation and advance latestSlot_/latestGen_.
        slot.state.store(nextGen << 1U, std::memory_order_release);
        latestSlot_.store(victim, std::memory_order_release);
        latestGen_.store(nextGen, std::memory_order_release);
        return true;
    }

    // Multi-reader safe (arbitrary concurrent reader threads). Zero heap allocations, zero locks.
    // Copies the newest published cursor shape into `out` iff its generation differs from
    // `lastGen`, updating `lastGen` on success.
    bool copyIfNewer(uint64_t& lastGen, CursorShapeCopy& out) const noexcept {
        const uint64_t curGen = latestGen_.load(std::memory_order_acquire);
        if (curGen == 0ULL || curGen == lastGen) { return false; }

        for (size_t attempt = 0U; attempt < CURSOR_SHAPE_RING_SLOTS * 2U; ++attempt) {
            const uint32_t idx =
                latestSlot_.load(std::memory_order_acquire) % CURSOR_SHAPE_RING_SLOTS;
            const Slot& slot = slots_[idx];
            // Dekker R1: register reader with seq_cst before inspecting slot state.
            slot.activeReaders.fetch_add(1U, std::memory_order_seq_cst);
            // Dekker R2: verify slot is published (even, nonzero).
            const uint64_t st = slot.state.load(std::memory_order_seq_cst);
            if (st == 0ULL || (st & 1ULL) != 0ULL) {
                slot.activeReaders.fetch_sub(1U, std::memory_order_release);
                continue;
            }
            const uint64_t gen = st >> 1U;
            if (gen == lastGen) {
                slot.activeReaders.fetch_sub(1U, std::memory_order_release);
                return false;
            }
            out.generation = gen;
            out.kind = slot.kind;
            out.width = slot.width;
            out.height = slot.height;
            out.pitch = slot.pitch;
            out.byteSize = slot.byteSize;
            if (slot.byteSize > 0U && slot.byteSize <= MAX_CURSOR_SHAPE_BYTES) {
                std::memcpy(out.bytes.data(), slot.bytes.data(), slot.byteSize);
            }
            slot.activeReaders.fetch_sub(1U, std::memory_order_release);
            lastGen = gen;
            return true;
        }
        return false;
    }

    [[nodiscard]] uint64_t latestGeneration() const noexcept {
        return latestGen_.load(std::memory_order_acquire);
    }

    // Producer-side reset when stopping the capture hub. Safe even against late readers.
    void reset() noexcept {
        latestGen_.store(0ULL, std::memory_order_seq_cst);
        for (Slot& slot : slots_) {
            slot.state.store(0ULL, std::memory_order_seq_cst);
            while (slot.activeReaders.load(std::memory_order_seq_cst) != 0U) {
                std::this_thread::yield();
            }
            slot.byteSize = 0U;
        }
        latestSlot_.store(0U, std::memory_order_release);
        nextGen_ = 0ULL;
        writeCursor_ = 0U;
    }

  private:
    struct Slot {
        std::atomic<uint64_t> state{0ULL};
        mutable std::atomic<uint32_t> activeReaders{0U};
        uint8_t kind = 0U;
        uint32_t width = 0U;
        uint32_t height = 0U;
        uint32_t pitch = 0U;
        uint32_t byteSize = 0U;
        std::array<uint8_t, MAX_CURSOR_SHAPE_BYTES> bytes{};
    };

    std::array<Slot, CURSOR_SHAPE_RING_SLOTS> slots_{};
    std::atomic<uint32_t> latestSlot_{0U};
    std::atomic<uint64_t> latestGen_{0ULL};
    uint64_t nextGen_ = 0ULL;
    uint32_t writeCursor_ = 0U;
};

} // namespace satellite::screen
